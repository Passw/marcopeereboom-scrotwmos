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
 * installer/appliance.c, the lay-down of a dom0 with worlds, and
 * `swmtool install' running it.
 *
 * Without root:
 *   - the release directory is read, and refused when a part is missing,
 *     wrong or a link: no stub, an empty or oversize one, an agent that is
 *     not executable, a keymap that is not a layout, an image with no room
 *     for a signature or over the cap; an image not signed by the release
 *     key is refused by provision_check;
 *   - an answer of three worlds (A/B, rescue, a decoy VM) makes four
 *     slots and five images: a root per world (A and B name one), a home
 *     per container world,
 *     each named anew (random hex, no two alike, none again in a second
 *     install, a second run of this program), each with its
 *     fill, a container root's saying home, the VM's nohome, and swmtool
 *     fill root takes that argv, the world's own packages in it (not xbps
 *     names: a misuse); each slot's config names its own root, a
 *     container its home and agent, the VM swm-vmm and no home, and parses
 *     (conf_check: its keys, its binds' key names); the keys spectrwm's,
 *     the proof's apps TEST-key probes when their set is there; hotplug and dhcp follow the answer; each
 *     slot's color is its place in its world (A's, B's; a one-slot
 *     world's A's); the session_default owns every workspace, no
 *     workspace_session laid; a world's session fields, by default and
 *     as answered -- a container's network, LANG (TERM kept) and process
 *     limit, the resolver bind with host alone, a VM's network alone (nat
 *     with DHCP, none without) and no session_ram; ab's VM sessions, a
 *     root of each after each of ab's roots, filled as a VM world's,
 *     each slot's config naming its own with a VM's lines, a uid of its
 *     own, a color of its own by its place (the slot's row, A's or B's)
 *     and its workspaces, parsing, the share reaching them in a sharing
 *     world, rescue's and the decoy's naming none;
 *     built with the TEST
 *     key each config has the verifier's probes, built with a release key
 *     none, and still parses (test_appliance_release: this file again,
 *     without the TEST flag, run to the slot configs and no further);
 *   - the layout: swap auto (RAM and a tenth, rounded up to a GiB, at
 *     least one, whatever the disk), none, or sized, as
 *     partition 2 with swmdata after it; a disk with just room taken, one
 *     MiB less and a swap under 256 MiB refused; the ESP at its floor, and
 *     past it (within bounds) for a large image;
 *   - refused: a keyboard other than the media's, a zone other than UTC,
 *     a plain-http repo (a local one is taken), more slots than keys.wrap
 *     holds (eight taken);
 *   - the passwords file: taken, bound by name in any order; refused when
 *     readable by others, when a slot has none, when a name is unknown or
 *     given twice, when a line is not "username password" -- and no
 *     refusal names a username or a password; --batch with no file
 *     refused; provision_check refuses a short password;
 *   - the passwords asked on a terminal (a pty): each twice, echo off, a
 *     slot's password short of the floor asked again at once, said once
 *     by the slot's number; each slot holds its own; what was typed is on
 *     no output, and the terminal echoed none of it;
 *   - the plan: the old partition 1 shredded (C), the GPT (a script that
 *     writes nothing else), the partitions proved and the ESP zeroed (C),
 *     the ESP vfat and swap filled, its size on the step's line (a script
 *     run with the plan's arguments and stand-in tools, in a /dev/mapper
 *     of its own: its mapping closed, udev settled first, when the fill
 *     fails; after a fill, udev settled (one that fails is no failure),
 *     then one close, cryptsetup asked, and none left; a close that
 *     leaves the mapping fails the step, after one more; a close that
 *     fails is closed again by the trap), or, swap_fill = no, the swap
 *     partition made and nothing filled or opened, the lay-down (C); the
 *     scripts in a clean environment; with a backup disk, still five
 *     steps, the format's line saying it, the disk erased (wipefs) and
 *     made one xfs of its UUID;
 *   - a root's own files, laid under its root fd (under the umask the
 *     install gives each fill, 022): the locale, the fonts, foot, the
 *     resolver file (a link there kept), the root 0755, .old_root, the
 *     home's mount point only with a home, the agent, and C.UTF-8's,
 *     en_US's and the root's language's line enabled in libc-locales; a link
 *     in the image never sends a write out of it, and a planted link, FIFO
 *     or oversize locale file is refused;
 *   - swmtool: built with no release key it refuses; a test hook is not
 *     honoured on a disk that is not a loop device, the release beside the
 *     binary is read; a dry run with worlds renders the plan and no
 *     password; --passwords with no worlds is refused;
 *   - a rescue root holds the swmtool it was given, 0755, and its motd
 *     (add, open, close, a mirror), which its bashrc.d snippet prints; a
 *     world root neither; a rescue root with none to copy is refused;
 *   - the boot update, upgrade_boot, on an ESP the provisioner laid (an
 *     A/B world at one version): A's boot blob is the release, B's A's old
 *     image, each config's files as they were and its boot field its new
 *     image's header digest, keys.wrap as it was, no .new left, every
 *     entry the update's one time, every file born again (statx btime)
 *     in name order; A's version and date again taken, an
 *     older release taken with --force, and B going back (A and B
 *     named the other way round) too.  Refused, the ESP as it was
 *     (contents and modify times), both passwords wiped, no username said:
 *     a release not the release key's, for another architecture or
 *     handoff, older by version or by date; a time not whole even seconds;
 *     another update holding the ESP's lock;
 *     A and B one username; a wrong password for A, for B; A and B of two
 *     worlds; A's boot image not the release key's; no keys.wrap, one that
 *     does not parse; A's boot blob or B's config gone; a torn A; B going
 *     back without --force; keys that cannot be locked in memory.  A
 *     blob that cannot be written, each in turn: B's boot image leaves
 *     all as it was; B's config, A as it was; A's boot image or config, B
 *     A's old boot image paired with its own config, A's config as it was;
 *     each way every entry the update's one time.  A stale .new is removed
 *     first;
 *   - swmtool update-boot: a usage; no release key, a release not there, or a
 *     broken one (by path or URL) refused before any credential is asked;
 *     a good one (by path or URL, fetched to a temp file removed after)
 *     checked, then root, then the credentials, --force too; not
 *     dumpable while a fetch stalls, before anything is read; the rescue
 *     set carries curl; a URL that redirects followed; a URL that does
 *     not answer refused;
 *   - swmtool add: a usage; a repo, or a package word off the answer's
 *     rule (an option, a comma list, empty), refused before root; then a
 *     passwords line of another username, or two lines.
 * As root, on a loop disk (a sparse file), `swmtool install --batch':
 *   - each refusal before the disk -- a short password, a passwords file
 *     others can read, another keyboard, a broken signature, a disk the
 *     kernel holds -- exits 3 (INSTALL_EXIT_UNWRITTEN) and leaves the disk
 *     as it was, zeros;
 *   - a fill that fails exits 1, the disk written (not zeros), and leaves
 *     no keys.wrap and no stub on the ESP, and no mapping;
 *   - swap_fill = no: partition 2 is made, and a mark on the disk there
 *     before the install is there after it;
 *   - the install, run under a 077 umask (the test hooks said aloud) with
 *     --log: each fill's stdout and stderr are in that log, 0600, and not
 *     in swmtool's own output, which has its steps and "filling" lines; the
 *     stub at \EFI\BOOT\BOOTX64.EFI, keys.wrap; swap is partition 2,
 *     filled; each slot's credential unwraps its world's master and opens
 *     its sealed config, whose hostname is the answer's and whose image is
 *     its world's root, named anew (random hex: A and B one root, rescue
 *     and the decoy their own, one home for A and B and another for
 *     rescue: the names the later legs open by); the disk key opens
 *     swmdata; the five images are there, each thin and as large as
 *     swmdata, all five with one access and
 *     modify time; each root opens with
 *     keys_data_key(master, label) and holds its fill's mark, 0644, and
 *     the directories its fill made 0755 (the install's umask, which each
 *     fill inherits, not its caller's); each home opens with its world's
 *     key, is the session uid's, 0700, with every entry of /etc/skel;
 *   - an old install's partition 1 is shredded where the new layout does
 *     not cover it, and nothing past it is touched (the control); the new
 *     ESP is zeroed whole; on a 4Kn disk the partitions lie where proved;
 *     a table not the layout's is refused before anything is written;
 *   - killed while its fill runs, started from a stand-in host whose / is
 *     shared: its mounts (the ESP, swmdata, the image) never reach that
 *     host (what it mapped is then closed, its ESP freed: cleanup, not a
 *     proof -- the stand-in's namespace ends with it);
 *   - the install's ESP: each file born (vfat's creation time) in name
 *     order, the install having written each again;
 *   - the install's ESP found by its FAT32 label, as mkfs.vfat wrote it
 *     (or, this host with an ESP of its own, named among those found);
 *   - swmtool update-boot: a passwords file of one line or three, or none
 *     and no terminal, refused before the ESP is mounted; then on the
 *     install's ESP (SWM_EFI, the hook, on a loop device): A the release,
 *     B A's old image, each paired, the stub and keys.wrap as they were,
 *     one time on every entry, every file born again in name order, the
 *     ESP no one's after; the release it
 *     replaced, older, refused, and taken with --force; off a loop
 *     device the hook is not honoured;
 *   - ab's VM sessions laid down: each slot's config names its own image
 *     for each, and each opens under ab's master (keys_data_key) with
 *     its fill's mark, the session's name, nohome;
 *   - swmtool add --session vm1: the packages in vm1's root, not in the
 *     world's own or vm2's; a session the world has not, and --session
 *     on update-root, refused;
 *   - swmtool add on the install, the stand-in xbps-install (xbps_standin)
 *     laid in the roots and run as the root's own (SWM_XBPS, the hook),
 *     which holds its sandbox to the root alone (xbps_standin.c says how):
 *     marco's root mapped, the stand-in on it with the packages (-R and
 *     the mirror with --repo), its mark in that root and not in marcob's,
 *     no mapping left, the store one time, the ESP's bytes as they were,
 *     no slot or username said; refused: a wrong password, a username not
 *     there, a VM world, a root that does not open under its key, the
 *     root flocked by another, a config sealed anew naming no root, a
 *     root whose /etc is a link out of it (nothing made through it); an
 *     xbps-install that fails exits 1, closed plain, the store one time,
 *     a process it leaves in the root ended with it; while it runs neither
 *     swmtool nor the two it forked holds the username or the config, and
 *     the mapping held open meanwhile is said still mapped, then goes;
 *   - swmtool open and close, in a child's mount namespace with a tmpfs on
 *     /mnt: marco's world read-only, its root's mark and its home, a write
 *     refused; opened twice, or added to while open, refused; closed:
 *     unmounted, unmapped, the store one time; --rw, a write lands in the
 *     image; a close of a world not open, a wrong password, a root in use,
 *     refused; a VM world, its one image at root;
 *   - read-boot-log copies a log's regular files only: a link or a
 *     directory planted there is left behind;
 *   - no log holds a password; no mapping, mount or loop device is left,
 *     counted against the start.
 */

#include "installer/appliance.h"
#include "installer/install.h"
#include "installer/ct.h"		/* VM_DIR, CT_DIR, CT_USER */
#include "lib/libsession/dmcrypt.h"
#include "e2e.h"
#include "tally.h"
#include "lib/libsession/dom0_fstab.h"	/* dom0_label_dev */
#include "lib/libsession/gpu.h"
#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/mon_nicm.h"	/* mon_nicm_apply */
#include "lib/libsession/mon_place.h"	/* a place's record */
#include "lib/libsession/mon_points.h"	/* a home's points */
#include "lib/libsession/session.h"	/* session_store_stamp */
#include "lib/libsession/session_caps.h"
#include "mem_holds.h"
#include "place_fixture.h"

#include <sys/file.h>	/* flock */
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>	/* major, minor */
#include <sys/wait.h>

#include <linux/filter.h>
#include <linux/fs.h>	/* BLKGETSIZE64 */
#include <linux/loop.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <dirent.h>
#include <crypt.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "kernels_fixture.h"

/* byol's password_hash at the install's cost (INSTALL_HASH_ROUNDS). */
#define HASH	"$6$rounds=1000000$abc$def"

static const char	*tcase;		/* the case under test */

#define TEST(name)	(tcase = (name))
#define PASS()		tally_pass("%s", tcase)
#define FAILM(m)	tally_fail("%s: %s", tcase, (m))
#define SKIPM(m)	tally_skip_note(1, "%s: %s", tcase, (m))

/*
 * The base install's images: ab's root (its slots share it) and home,
 * rescue's root and home, the decoy's root.
 */
#define BASE_IMAGES	5
/* And a kernel store a world, after them (no label: named by its master). */
#define BASE_STORES	3
/* The loop disk: room for the ESP, swap and swmdata's five thin images. */
#define DISK_BYTES	(8ULL << 30)
/* The whole run, root half included, well inside this. */
#define WATCHDOG_S	1800
/* A disk the legs without root name: not there, so no partition 1. */
#define FAKE_DISK	"/dev/loop9999"
#define MIB		(1ULL << 20)
#define GIB		(1ULL << 30)
/* A disk with just room: the ESP at its floor, swmdata at its least. */
/* The ESP and its twin, swmdata between. */
#define ROOM		(2 * MIB + 2 * APPLIANCE_ESP_MIN_MIB * MIB + \
			    APPLIANCE_SWMDATA_MIN_BYTES)
/* What an answer adds when the leg says nothing. */
#define EXTRA_DEFAULT	"allow_hotplug = yes\n"
/*
 * ab without its share, unless a leg names it (answer_at): the share's
 * own legs give it one.
 */
#define NOSHARE		"world_share[ab] = no\n"
/*
 * A second A/B world, work, given first: each with its own share, its own
 * session in it (none is by default).
 */
#define SHARE_EXTRA	EXTRA_DEFAULT "world[work] = ab\n" \
			"world_users[work] = ann,annb\n" \
			"world_share[ab] = yes\nworld_share[work] = yes\n"
/* Two VM sessions of ab: vm1 guest, vm2 none. */
#define VMS		"world_session[vm1] = ab\n" \
			"world_session_ws[vm1] = 3-5,9\n" \
			"world_session[vm2] = ab\n" \
			"world_session_ws[vm2] = 10\n" \
			"world_session_net[vm2] = none\n"
#define REPO		"https://repo-fastly.voidlinux.org/current"
/* ns_sh's own exit: its namespace could not be set up. */
#define NS_UNSET	125

static char	dir[] = "/var/tmp/appliance-test.XXXXXX";
/*
 * The test's own directory: mkkeys, conf_check and swmtool-test are built
 * beside it, swmtool one up.
 */
static char	bindir[512];
/* unlock's node, this run's (SWM_UNLOCK_NODE): /dev is every run's. */
static char	unode[40];

/* The answer every leg starts from; the last %s is what the leg adds. */
static const char	answer_fmt[] =
	"base = dom0\n"
	"keyboard = %s\n"
	"disk = %s\n"
	"timezone = %s\n"
	"hostname = orchard\n"
	"repo = %s\n"
	"%s"
	"world[ab] = ab\n"
	"world_users[ab] = marco,marcob\n"
	"world_packages[ab] = shell,firefox\n"
	"world_apps[ab] = htop,mpv\n"
	"world[rescue] = rescue\n"
	"world_users[rescue] = rescue\n"
	"world[orchid] = decoy\n"
	"world_users[orchid] = decoy\n";

/* The slots' passwords, in the answer's order. */
static const char *const	users[4] = { "marco", "marcob", "rescue",
    "decoy" };
static const char *const	passes[4] = { "banana12", "cherry12",
    "rescue12", "decoy123" };

static void
put(const char *path, const void *buf, size_t len, mode_t mode)
{
	int	fd;

	(void)unlink(path);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode)) < 0 ||
	    write(fd, buf, len) != (ssize_t)len || fchmod(fd, mode) != 0 ||
	    close(fd) != 0)
		err(1, "%s", path);
}

static void
puts_to(const char *path, const char *s, mode_t mode)
{
	put(path, s, strlen(s), mode);
}

/* A whole file; NULL if it cannot be read. */
static uint8_t *
slurp(const char *path, size_t *len)
{
	struct stat	 sb;
	uint8_t		*buf;
	int		 fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (NULL);
	if (fstat(fd, &sb) != 0 || (buf = malloc((size_t)sb.st_size +
	    1)) == NULL) {
		(void)close(fd);
		return (NULL);
	}
	if (read(fd, buf, (size_t)sb.st_size) != (ssize_t)sb.st_size) {
		free(buf);
		(void)close(fd);
		return (NULL);
	}
	buf[sb.st_size] = '\0';
	(void)close(fd);
	*len = (size_t)sb.st_size;
	return (buf);
}

/* dir/<name> into out. */
static void
at(const char *name, char *out, size_t cap)
{
	if ((size_t)snprintf(out, cap, "%s/%s", dir, name) >= cap)
		errx(1, "%s/%s: too long", dir, name);
}

/* The version and date release_at signs its image with. */
#define REL_VERSION	7U
#define REL_DATE	1790000000ULL

/*
 * A release directory at dir/<name>: a stub, an agent, the VM kernels
 * (kernels_fixture), the keymap, and a
 * payload signed with the TEST release key -- the key this test and
 * swmtool-test are built with -- by mkkeys -r, the one test signer, its
 * header saying version and date, env (a shell prefix: a forged
 * architecture or handoff) set for it.  sigflip breaks the signature.
 * Beside it the release's stub, by mkkeys -b: a stand-in loader that pins
 * the release key, as the real one does.
 */
static void
stub_payload_of(uint8_t *raw, size_t len)
{
	size_t	i;
	int	test;

	for (i = 0; i < len; i++)
		raw[i] = (uint8_t)(i * 13 + 5);
	memcpy(raw, "MZ", 2);
	memcpy(raw + 64, appliance_release_key(&test), KEYS_SIGN_PK_LEN);
}

static void
release_of(const char *name, int sigflip, unsigned int version,
    unsigned long long date, const char *env)
{
	char	 d[256], p[600], sp[600], pay[600], cmd[2048];
	uint8_t	 raw[4096], *s;
	size_t	 n, i;

	at(name, d, sizeof(d));
	(void)mkdir(d, 0755);
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_STUB);
	puts_to(p, "MZ the test stub\n", 0644);
	/* The worlds' repo: its index, what appliance_media asks of it. */
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_REPO_NAME);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/%s/x86_64-repodata", d,
	    APPLIANCE_REPO_NAME);
	puts_to(p, "the test repo\n", 0644);
	/* The VM kernels, signed with the TEST kernel key. */
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_KERNELS_NAME);
	if (kernels_fixture(p, 2, 4096, 'k', NULL) != 0)
		errx(1, "kernels_fixture");
	/* The layouts an install may pick: us and de, compiled stand-ins. */
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_KEYMAPS);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/%s/us.xkb", d, APPLIANCE_KEYMAPS);
	puts_to(p, "xkb_keymap { us };\n", 0644);
	(void)snprintf(p, sizeof(p), "%s/%s/de.xkb", d, APPLIANCE_KEYMAPS);
	puts_to(p, "xkb_keymap { de };\n", 0644);
	for (i = 0; i < sizeof(raw); i++)
		raw[i] = (uint8_t)(i * 7);
	(void)snprintf(pay, sizeof(pay), "%s/payload", d);
	put(pay, raw, sizeof(raw), 0644);
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_IMAGE);
	(void)unlink(p);
	(void)snprintf(cmd, sizeof(cmd), "%s SWM_IMAGE_VERSION=%u "
	    "SWM_IMAGE_DATE=%llu '%s/mkkeys' -r '%s' '%s' 2>/dev/null", env,
	    version, date, bindir, d, pay);
	if (system(cmd) != 0)
		errx(1, "mkkeys -r");
	stub_payload_of(raw, sizeof(raw));
	(void)snprintf(sp, sizeof(sp), "%s/stub", d);
	put(sp, raw, sizeof(raw), 0644);
	(void)snprintf(cmd, sizeof(cmd), "%s SWM_IMAGE_VERSION=%u "
	    "SWM_IMAGE_DATE=%llu '%s/mkkeys' -b '%s' '%s' 2>/dev/null", env,
	    version, date, bindir, d, sp);
	(void)snprintf(sp, sizeof(sp), "%s/%s", d, APPLIANCE_STUB_SIGNED);
	(void)unlink(sp);
	if (system(cmd) != 0)
		errx(1, "mkkeys -b");
	if (sigflip) {
		if ((s = slurp(p, &n)) == NULL)
			err(1, "%s", p);
		s[5] ^= 0x01;
		put(p, s, n, 0644);
		free(s);
	}
}

/* release_of the version and date this test's installs say. */
static void
release_at(const char *name, int sigflip)
{
	release_of(name, sigflip, REL_VERSION, REL_DATE, "");
}

/*
 * mkkeys -r into a fresh dir/<name>, env set before it (a shell prefix):
 * its exit status, and whether it wrote the image; -1 when it did not run.
 */
static int
mkkeys_r(const char *name, const char *env, int *wrote)
{
	char		d[256], p[600], cmd[2048];
	struct stat	sb;
	int		st;

	at(name, d, sizeof(d));
	(void)mkdir(d, 0755);
	(void)snprintf(p, sizeof(p), "%s/%s", d, APPLIANCE_IMAGE);
	(void)unlink(p);
	(void)snprintf(cmd, sizeof(cmd), "%s '%s/mkkeys' -r '%s' "
	    "'%s/rel/payload' 2>/dev/null", env, bindir, d, dir);
	st = system(cmd);
	*wrote = stat(p, &sb) == 0;
	return (st == -1 || !WIFEXITED(st) ? -1 : WEXITSTATUS(st));
}

/*
 * An answer at dir/<name>; extra (NULL: EXTRA_DEFAULT) adds keys, and
 * NOSHARE unless it names ab's share.
 */
static void
answer_at(const char *name, const char *kbd, const char *disk,
    const char *tz, const char *repo, const char *extra)
{
	char	p[512], *s, *x;

	at(name, p, sizeof(p));
	if (extra == NULL)
		extra = EXTRA_DEFAULT;
	if (asprintf(&x, "%s%s", extra, strstr(extra, "world_share[ab]") !=
	    NULL ? "" : NOSHARE) < 0)
		err(1, "asprintf");
	if (asprintf(&s, answer_fmt, kbd, disk, tz, repo, x) < 0)
		err(1, "asprintf");
	puts_to(p, s, 0600);
	free(s);
	free(x);
}

/* The passwords file at dir/<name>, mode; badone makes slot 4's non-ASCII. */
static void
passwords_at(const char *name, mode_t mode, int badone)
{
	char	p[512], buf[512];
	size_t	i, n = 0;

	for (i = 0; i < 4; i++)
		n += (size_t)snprintf(buf + n, sizeof(buf) - n, "%s %s\n",
		    users[i], badone && i == 3 ? "caf\xc3\xa9-cafe" :
		    passes[i]);
	at(name, p, sizeof(p));
	put(p, buf, n, mode);
}

/*
 * Run f(a) with stderr caught into buf, whole; f's return.  The caught
 * text is the refusal's reason; one cut short could hide what a leg wants
 * absent (a secret), so more than buf holds stops the test.
 */
static int
caught(int (*f)(void *), void *arg, char *buf, size_t cap)
{
	char		errf[] = "/tmp/appliance-err.XXXXXX";
	struct stat	sb;
	ssize_t		n;
	int		fd, saved, rc;

	if ((fd = mkstemp(errf)) < 0)
		err(1, "mkstemp");
	(void)unlink(errf);
	(void)fflush(stderr);
	if ((saved = dup(STDERR_FILENO)) < 0 ||
	    dup2(fd, STDERR_FILENO) < 0)
		err(1, "caught: dup");
	rc = f(arg);
	(void)fflush(stderr);
	if (dup2(saved, STDERR_FILENO) < 0)
		err(1, "caught: stderr back");
	(void)close(saved);
	if (fstat(fd, &sb) != 0 || sb.st_size < 0 ||
	    (size_t)sb.st_size >= cap ||
	    (n = pread(fd, buf, (size_t)sb.st_size, 0)) != sb.st_size)
		errx(1, "caught: unreadable, or over %zu bytes", cap - 1);
	buf[n] = '\0';
	(void)close(fd);
	return (rc);
}

/* fill_byol_versions' arguments, for caught. */
struct versions {
	const char	*tree, *root;
	int		 force;
	char		*now, *was;
};

static int
versions_in(void *arg)
{
	const struct versions	*v = arg;

	return (fill_byol_versions(v->tree, v->root, v->force, v->now, v->was,
	    64));
}

/* fill_byol_versions, what it says in buf. */
static int
caught_versions(const char *tree, const char *root, int force, char *now,
    char *was, char *buf, size_t cap)
{
	struct versions	v = { tree, root, force, now, was };

	return (caught(versions_in, &v, buf, cap));
}

/* appliance_room's arguments, for caught: byol's ESP and root floor. */
struct room {
	unsigned long long	disk;
	unsigned long		swap;
};

static int
room_in(void *arg)
{
	const struct room	*r = arg;

	return (appliance_room("/dev/fake", r->disk, INSTALL_BYOL_ESP_MIB,
	    r->swap, INSTALL_BYOL_ROOT_MIN, "root"));
}

/* An appliance from answer and release, for a disk and RAM; 0, or -1. */
struct built {
	struct install_answer	ans;
	struct appliance	app;
	const char		*answer, *release, *disk;
	unsigned long long	 disk_bytes, ram_bytes;
};

static int
build(void *arg)
{
	struct built		*b = arg;
	struct appliance_target	 t;
	char			 a[512], r[512];

	memset(&b->ans, 0, sizeof(b->ans));
	memset(&b->app, 0, sizeof(b->app));
	at(b->answer, a, sizeof(a));
	at(b->release, r, sizeof(r));
	if (answer_parse(a, &b->ans) != 0)
		return (-1);
	memset(&t, 0, sizeof(t));
	t.disk = b->disk;
	t.disk_bytes = b->disk_bytes;
	t.ram_bytes = b->ram_bytes;
	t.esp = "/mnt";
	t.fill = "/fill";
	if (appliance_media(r, &b->app.media) != 0 ||
	    appliance_compute(&b->ans, &t, &b->app) != 0)
		return (-1);
	return (0);
}

static void
unbuild(struct built *b)
{
	appliance_free(&b->app);
	answer_free(&b->ans);
}

/* appliance_esp_boot, for caught. */
struct esp_boot {
	const struct appliance	*a;
	const char		*esp;
};

static int
esp_boot(void *arg)
{
	struct esp_boot	*e = arg;

	return (appliance_esp_boot(e->a, e->esp));
}

/*
 * Does every entry under top -- and top itself when self: a FAT root has
 * no directory entry, so no time to hold -- carry the modify time t, or,
 * with t->tv_sec 0, the first one met, then set into t?
 */
static int
one_mtime(const char *top, struct timespec *t, int self)
{
	struct stat	 st;
	struct dirent	*de;
	DIR		*d;
	char		 p[1024];
	int		 ok = 1;

	if (self) {
		if (lstat(top, &st) != 0)
			return (0);
		if (t->tv_sec == 0)
			*t = st.st_mtim;
		if (st.st_mtim.tv_sec != t->tv_sec ||
		    st.st_mtim.tv_nsec != t->tv_nsec)
			return (0);
	}
	if ((d = opendir(top)) == NULL)
		return (0);
	while (ok && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", top, de->d_name);
		if (lstat(p, &st) != 0)
			ok = 0;
		else if (S_ISDIR(st.st_mode))
			ok = one_mtime(p, t, 1);
		else {
			if (t->tv_sec == 0)
				*t = st.st_mtim;
			ok = st.st_mtim.tv_sec == t->tv_sec &&
			    st.st_mtim.tv_nsec == t->tv_nsec;
		}
	}
	(void)closedir(d);
	return (ok);
}

/*
 * Plant, in swmdata mounted at smnt, what any world holding the disk key
 * could leave in its log: a file, a link to dir/secret (a file of the
 * host's, 0600), and a directory.  0, or -1.
 */
static int
plant_log(const char *smnt)
{
	char	p[700], sec[600];
	int	fd;

	at("secret", sec, sizeof(sec));
	if ((fd = open(sec, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    write(fd, "the-secret\n", 11) != 11 || close(fd) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/log", smnt);
	if (mkdir(p, 0755) != 0 && errno != EEXIST)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/log/ok", smnt);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
	    write(fd, "ok\n", 3) != 3 || close(fd) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/log/leak", smnt);
	if (symlink(sec, p) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/log/sub", smnt);
	return (mkdir(p, 0755));
}

/* The store under swmdata mounted at smnt given its one time.  0, or -1. */
static int
stamp_store(const char *smnt)
{
	char	p[700];
	int	fd, rc;

	(void)snprintf(p, sizeof(p), "%s/" SESSION_IMAGE_STORE, smnt);
	if ((fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	rc = session_store_stamp(fd);
	(void)close(fd);
	return (rc);
}

/*
 * Are the lines of s, "<atime> <mtime> <name>", two or more, every time in
 * them one value?  1 if so.
 */
static int
one_time_lines(const char *s)
{
	long long	a, m, t = -1;
	int		n = 0, used;

	while (sscanf(s, "%lld %lld %*s%n", &a, &m, &used) == 2) {
		if (t == -1)
			t = a;
		if (a != t || m != t)
			return (0);
		n++;
		s += used;
		while (*s == '\n')
			s++;
	}
	return (*s == '\0' && n >= 2);
}

/*
 * read-boot-log.sh on dev as marco, into dir/bl: what it copied is the
 * planted file alone, the link and the directory left behind, and beside
 * it the store's times, one.  1 if so.
 */
static int
read_log_only_files(const char *dev)
{
	char		 out[600], p[700], build[600], *got;
	DIR		*d;
	struct dirent	*de;
	size_t		 len, n = 0;
	pid_t		 pid;
	int		 st, ok;

	at("bl", out, sizeof(out));
	(void)snprintf(build, sizeof(build), "%s/..", bindir);
	(void)fflush(NULL);
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (pid == 0) {
		int	null = open("/dev/null", O_WRONLY);

		if (null < 0 || dup2(null, STDOUT_FILENO) < 0 ||
		    dup2(null, STDERR_FILENO) < 0 ||
		    setenv("SWM_WPASS", passes[0], 1) != 0 ||
		    setenv("BUILDDIR", build, 1) != 0)
			_exit(127);
		execl("/bin/sh", "sh",
		    REGRESS_DIR "/../scripts/appliance/read-boot-log.sh",
		    dev, users[0], out, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		return (0);
	if ((d = opendir(out)) == NULL)
		return (0);
	ok = 1;
	while (ok && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		n++;
		ok = strcmp(de->d_name, "ok") == 0 ||
		    strcmp(de->d_name, "images.times") == 0;
	}
	(void)closedir(d);
	(void)snprintf(p, sizeof(p), "%s/ok", out);
	got = ok ? (char *)slurp(p, &len) : NULL;
	if (!ok || n != 2)
		printf("\n    %zu files, or one not ok or images.times", n);
	ok = ok && n == 2 && got != NULL && strcmp(got, "ok\n") == 0;
	free(got);
	/* The store's times beside it: the install's one, the store's too. */
	(void)snprintf(p, sizeof(p), "%s/images.times", out);
	got = ok ? (char *)slurp(p, &len) : NULL;
	if (ok && got != NULL && !one_time_lines(got))
		printf("\n    not one time:\n%s", got);
	ok = ok && got != NULL && one_time_lines(got);
	free(got);
	return (ok);
}

/*
 * Is s an image name as label_new makes them: APPLIANCE_LABEL_BYTES in
 * hex, lower case, nothing else?
 */
static int
label_is_new(const char *s)
{
	size_t	i;

	for (i = 0; i < 2 * APPLIANCE_LABEL_BYTES; i++)
		if (!((s[i] >= '0' && s[i] <= '9') ||
		    (s[i] >= 'a' && s[i] <= 'f')))
			return (0);
	return (s[i] == '\0');
}

/*
 * --labels <dir>: a second install, in a process of its own, as a real one
 * is: build the fixture answer from the running test's dir and print its
 * image names, one a line.  The caller's dir is not this process's to
 * remove, so no cleanup is set.  0, or 1.
 */
static int
labels_of(const char *d)
{
	struct built	b;
	char		said[8192];
	size_t		i;

	if (strlen(d) != sizeof(dir) - 1)
		return (1);
	memcpy(dir, d, sizeof(dir));
	memset(&b, 0, sizeof(b));
	b.answer = "a.conf";
	b.release = "rel";
	b.disk = FAKE_DISK;
	b.disk_bytes = 64 * GIB;
	b.ram_bytes = 4 * GIB;
	/* Its words (the TEST key's banner) only when it fails. */
	if (caught(build, &b, said, sizeof(said)) != 0) {
		fputs(said, stderr);
		return (1);
	}
	/* Each named anew: a kernel store is named by its master. */
	for (i = 0; i < b.app.in.nimage; i++)
		if (!b.app.image[i].kernels)
			printf("%s\n", b.app.image[i].label);
	unbuild(&b);
	return (fflush(stdout) != 0);
}

/*
 * Run this program again with --labels, as a second install, and take its
 * six image names into lab, each checked for what label_new makes.  0, or
 * -1.
 */
static int
install_labels(char lab[BASE_IMAGES][2 * APPLIANCE_LABEL_BYTES + 1])
{
	char	 got[BASE_IMAGES * (2 * APPLIANCE_LABEL_BYTES + 1) + 1];
	char	*l, *save;
	size_t	 len = 0, n;
	ssize_t	 r;
	pid_t	 pid;
	int	 pp[2], st;

	(void)fflush(NULL);
	if (pipe(pp) != 0 || (pid = fork()) < 0)
		err(1, "pipe or fork");
	if (pid == 0) {
		(void)close(pp[0]);
		if (dup2(pp[1], STDOUT_FILENO) < 0)
			_exit(1);
		execl("/proc/self/exe", "test_appliance", "--labels", dir,
		    (char *)NULL);
		_exit(1);
	}
	(void)close(pp[1]);
	while (len < sizeof(got) - 1 && (r = read(pp[0], got + len,
	    sizeof(got) - 1 - len)) > 0)
		len += (size_t)r;
	got[len] = '\0';
	(void)close(pp[0]);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		return (-1);
	for (n = 0, l = strtok_r(got, "\n", &save); l != NULL;
	    n++, l = strtok_r(NULL, "\n", &save)) {
		if (n == BASE_IMAGES || !label_is_new(l))
			return (-1);
		(void)snprintf(lab[n], sizeof(lab[n]), "%s", l);
	}
	return (n == BASE_IMAGES ? 0 : -1);
}

/* The passwords leg: file (a name under dir) or NULL, batch. */
struct pw {
	struct built	*b;
	const char	*file;
	int		 batch;
};

static int
pw_read(void *arg)
{
	struct pw	*p = arg;
	char		 f[512];

	if (p->file == NULL)
		return (appliance_passwords(&p->b->app, NULL, p->batch));
	at(p->file, f, sizeof(f));
	return (appliance_passwords(&p->b->app, f, p->batch));
}

static int
check_in(void *arg)
{
	return (provision_check(arg));
}

/* The pty leg waits this long, all told, before it gives up. */
#define TTY_WAIT_MS	10000

/* The passwords asked on a terminal: what is typed, what came out. */
struct tty_leg {
	struct built		*b;
	const char *const	*typed;		/* each line, in order */
	size_t			 ntyped;
	char			 out[4096];	/* the child's stdout */
	char			 err[4096];	/* its stderr */
	char			 echo[4096];	/* what the terminal echoed */
	int			 echo_on;	/* the echo, after the child */
	char *const		*argv;		/* exec'd, else run */
	int			(*run)(void *);	/* the child's, else passwords */
	void			*arg;
	const char		*first;		/* typed at once, the echo on */
	int			 shown;		/* each prompt shown as typed */
	const char		*intr_at;	/* a Ctrl-C once this is out */
	size_t			 intr_n;	/* this many times */
};

/* How many times what is in s. */
static size_t
count_of(const char *s, const char *what)
{
	size_t	n = 0;

	while ((s = strstr(s, what)) != NULL) {
		n++;
		s += strlen(what);
	}
	return (n);
}

/* Write s to the /proc file at path, in one write; 0, or -1. */
static int
proc_put(const char *path, const char *s)
{
	ssize_t	len = (ssize_t)strlen(s);
	int	fd, rc;

	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = write(fd, s, (size_t)len) == len ? 0 : -1;
	(void)close(fd);
	return (rc);
}

/*
 * This process, not root, into a user namespace of its own where it is
 * root (its uid and gid mapped to 0), and a mount namespace that namespace
 * owns; root, into a mount namespace alone.  0, or -1.
 */
static int
own_ns(void)
{
	char	map[32];
	uid_t	uid = getuid();
	gid_t	gid = getgid();

	if (uid == 0)
		return (unshare(CLONE_NEWNS));
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 ||
	    proc_put("/proc/self/setgroups", "deny") != 0)
		return (-1);
	(void)snprintf(map, sizeof(map), "0 %lu 1", (unsigned long)uid);
	if (proc_put("/proc/self/uid_map", map) != 0)
		return (-1);
	(void)snprintf(map, sizeof(map), "0 %lu 1", (unsigned long)gid);
	return (proc_put("/proc/self/gid_map", map));
}

/*
 * sh -c cmd in a mount namespace of the child's (own_ns), private, with
 * src mounted on on (mount(2)'s type, flags and data): what cmd does
 * there, the host never sees.  The wait status, or -1; a namespace that
 * could not be set up (no root and no unprivileged user namespaces, no
 * on) exits NS_UNSET, which sh -c cmd never does here.
 */
static int
ns_sh(const char *cmd, const char *src, const char *on, const char *type,
    unsigned long flags, const char *data)
{
	pid_t	pid;
	int	st;

	(void)fflush(NULL);
	if ((pid = fork()) < 0)
		return (-1);
	if (pid == 0) {
		if (own_ns() != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount(src, on, type, flags, data) != 0) {
			warn("ns_sh: %s", on);
			_exit(NS_UNSET);
		}
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return (-1);
	return (st);
}

/*
 * Line i of tty_leg arg asked for in out: its prompt seen, a "? " each
 * (the question's mark); a Ctrl-C's once intr_at is out intr_n times.
 */
static int
tty_asked(const char *out, size_t i, void *arg)
{
	const struct tty_leg	*t = arg;

	if (count_of(out, "? ") < i + 1)
		return (0);
	return (strcmp(t->typed[i], E2E_TTY_INTR) != 0 || t->intr_at == NULL ||
	    count_of(out, t->intr_at) >= t->intr_n);
}

/*
 * A tty_leg's child when it has no run: 0 each slot its password, 1
 * not, 2 none.
 */
static int
tty_check(void *arg)
{
	struct tty_leg		*t = arg;
	struct appliance	*a = &t->b->app;
	size_t			 w, i, n = 0;

	if (appliance_passwords(a, NULL, 0) != 0)
		return (2);
	for (w = 0; w < a->in.nworld; w++)
		for (i = 0; i < a->world[w].nslot; i++)
			if (n >= sizeof(passes) / sizeof(passes[0]) ||
			    strcmp(a->world[w].slot[i].pass,
			    passes[n++]) != 0)
				return (1);
	return (0);
}

/*
 * t's child (t->argv, t->run, else tty_check), its stdin a pty's
 * slave, each of t's lines typed at its prompt (e2e_tty_run).  Its exit
 * status, or E2E_TTY_LATE (killed at the deadline), -1 (never ran).
 */
static int
tty_passwords(struct tty_leg *t)
{
	struct e2e_tty	e;
	int		rc;

	memset(&e, 0, sizeof(e));
	e.argv = t->argv;
	e.envp = environ;
	e.fn = t->run != NULL ? t->run : tty_check;
	e.arg = t->run != NULL ? t->arg : t;
	e.tty = E2E_TTY_IN;
	e.first = t->first;
	e.typed = t->typed;
	e.ntyped = t->ntyped;
	e.asked = tty_asked;
	e.asked_arg = t;
	e.shown = t->shown;
	e.ms = TTY_WAIT_MS;
	e.outfd = -1;
	e.out = t->out;
	e.outcap = sizeof(t->out);
	e.err = t->err;
	e.errcap = sizeof(t->err);
	e.echo = t->echo;
	e.echocap = sizeof(t->echo);
	rc = e2e_tty_run(&e);
	t->echo_on = e.echo_on;
	return (rc);
}

/*
 * Does s hold none of the secrets and names a refusal or a log must not:
 * a username, a password, the unknown name and password a bad file gave?
 */
static int
secrets_none(const char *s)
{
	static const char *const	more[] = { "mallory", "x12345678",
	    "seven77" };
	size_t				i;

	for (i = 0; i < 4; i++)
		if (strstr(s, users[i]) != NULL || strstr(s, passes[i]) != NULL)
			return (0);
	for (i = 0; i < sizeof(more) / sizeof(more[0]); i++)
		if (strstr(s, more[i]) != NULL)
			return (0);
	return (1);
}

/*
 * tty_leg runs: update's credentials (upgrade_creds) on dir/<arg>, an
 * ESP whose slot A is users[0]'s; and a password asked until it is arg
 * (upgrade_pass_until), as byol's until its root takes it.  Their exit:
 * 0, 3 (INSTALL_EXIT_UNWRITTEN), 1 failed, 4 what was taken not the
 * right one.
 */
static int
tty_creds(void *arg)
{
	struct upgrade_in	 in;
	char			*user[UPGRADE_SLOTS] = { NULL, NULL };
	char			*pass[UPGRADE_SLOTS] = { NULL, NULL };
	char			 e[512];
	size_t			 ulen[UPGRADE_SLOTS], plen[UPGRADE_SLOTS];
	int			 fd, r;

	memset(&in, 0, sizeof(in));
	at(arg, e, sizeof(e));
	if ((fd = open(e, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (1);
	r = upgrade_creds(fd, NULL, &in, user, ulen, pass, plen);
	(void)close(fd);
	if (r == 0 && (in.nslot != 1 || strcmp(user[0], users[0]) != 0 ||
	    strcmp(pass[0], passes[0]) != 0))
		r = 4;
	return (r < 0 ? 1 : r);
}

static int
pass_is(const char *pass, void *arg)
{
	return (strcmp(pass, arg) == 0 ? 0 : 1);
}

static int
tty_pass_until(void *arg)
{
	char	*pass;
	size_t	 len;
	int	 r;

	r = upgrade_pass_until(ask_secret, "Password? (will not echo, Enter to "
	    "stop)", "Wrong password, try again.", pass_is, arg, &pass, &len);
	if (r == 0 && strcmp(pass, arg) != 0)
		r = 4;
	return (r < 0 ? 1 : r);
}

/*
 * fill_root_files on dir/<root>, its home and rescue flags, the release's
 * worlds' repo and VM kernels the ones rescue copies (one not there when
 * norepo, nokern); stderr caught.
 */
struct files {
	const char	*root;
	int		 home;
	int		 rescue;
	int		 norepo;	/* worlds' repo not there */
	int		 nokern;	/* the VM kernels not there */
};

static int
files_in(void *arg)
{
	struct files	*f = arg;
	char		 r[512], own[512], kern[512];
	int		 fd, rc;

	at(f->root, r, sizeof(r));
	at(f->norepo ? "rel/none" : "rel/" APPLIANCE_REPO_NAME, own,
	    sizeof(own));
	at(f->nokern ? "rel/none" : "rel/" APPLIANCE_KERNELS_NAME, kern,
	    sizeof(kern));
	if ((fd = open(r, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	rc = fill_root_files(fd, r, own, kern, "ab", "de_DE.UTF-8", f->home,
	    f->rescue, 1);
	(void)close(fd);
	return (rc);
}

/* A byol root to fill: dir/<root>, and its serial console or NULL. */
struct byol_fill {
	const char	*root;
	const char	*serial;
};

/* fill_byol_files on a byol_fill, the tree dir/bt, user marco, keyboard de. */
static int
byol_in(void *arg)
{
	const struct byol_fill	*f = arg;
	char			 r[512], tree[512];
	int			 fd, rc;

	at(f->root, r, sizeof(r));
	at("bt", tree, sizeof(tree));
	if ((fd = open(r, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	rc = fill_byol_files(fd, r, "marco", "de", tree, f->serial);
	(void)close(fd);
	return (rc);
}

/*
 * A byol with two sessions: dev-a a container on 3-4 in the share, dev-b
 * a VM on 5 with no network.
 */
static const char	byol_sessions[] = "base = byol\nkeyboard = us\n"
    "disk = /dev/sdz\ntimezone = UTC\nuser = u\n"
    "password_hash = " HASH "\n"
    "session[dev-a] = container\nsession_ws[dev-a] = 3-4\n"
    "session_share[dev-a] = yes\n"
    "session[dev-b] = vm\nsession_ws[dev-b] = 5\n"
    "session_net[dev-b] = none\n";

/* byol_sessions parsed into ans, and its swm-wl.conf; NULL said. */
static char *
byol_sessions_conf(struct install_answer *ans)
{
	char	p[600];

	at("byol-sessions.plan", p, sizeof(p));
	puts_to(p, byol_sessions, 0600);
	if (answer_parse(p, ans) != 0)
		return (NULL);
	return (appliance_byol_conf(ans));
}

/*
 * The byol plan's session steps, from its config to the share, run as the
 * install runs them on target, dir/bs: each root's fill a stand-in that
 * says where it filled (bsfill.log, and a mark in the root), the homes'
 * and the share's swmtool fill itself.  0, or -1.
 */
static int
byol_sessions_lay(const char *conf, const struct install_answer *ans)
{
	struct plan	 pl, sub;
	char		 target[600], tool[600], rel[600], sh[2048];
	size_t		 k, last;
	int		 rc;

	at("bs", target, sizeof(target));
	at("bsfill", tool, sizeof(tool));
	at("rel", rel, sizeof(rel));
	(void)snprintf(sh, sizeof(sh), "#!/bin/sh\n"
	    "if [ \"$2\" = root ]; then\n"
	    "\techo \"$6 $9 ${11}\" >> '%s/bsfill.log'\n"
	    "\techo \"$6\" > \"${11}/filled\"\n"
	    "\texit 0\n"
	    "fi\n"
	    "exec '%s/swmtool-test' \"$@\"\n", dir, bindir);
	puts_to(tool, sh, 0755);
	(void)snprintf(sh, sizeof(sh), "%s/etc/scrotwmos", target);
	if (mkdirs(sh, 0755) != 0 || plan_compute(ans, "/dev/sdz", target,
	    tool, rel, conf, "s3kr1t", NULL,
	    "abcd1234-0000-4000-8000-0123456789ab",
	    "0123abcd-0000-4000-8000-00000000beef", "a1b2c3d4", 0, NULL,
	    &pl) != 0)
		return (-1);
	for (k = 0; k < pl.n && strcmp(pl.step[k].desc, "write "
	    "compositor's config, sessions'") != 0; k++)
		;
	for (last = k; last < pl.n && strcmp(pl.step[last].desc, "fill "
	    "share (swmtool fill share)") != 0; last++)
		;
	if (last == pl.n) {
		plan_free(&pl);
		return (-1);
	}
	sub.step = pl.step + k;
	sub.n = last - k + 1;
	rc = plan_execute(&sub);
	plan_free(&pl);
	return (rc);
}

/* dir/<log>'s last max bytes, printed, for a failure's reader. */
static void
show_tail(const char *log, size_t max)
{
	uint8_t	*got;
	size_t	 len;
	char	 p[600];

	at(log, p, sizeof(p));
	if ((got = slurp(p, &len)) != NULL) {
		printf("\n--- %s:\n%s", log,
		    (char *)got + (len > max ? len - max : 0));
		free(got);
	}
}

/* dir/<log>, printed, for a failure's reader. */
static void
show_log(const char *log)
{
	show_tail(log, SIZE_MAX);
}

/* Is dir/<rel> of type (S_IFDIR, S_IFREG, S_IFLNK), never followed? */
static int
is(const char *rel, mode_t type)
{
	struct stat	sb;
	char		p[600];

	at(rel, p, sizeof(p));
	return (lstat(p, &sb) == 0 && (sb.st_mode & S_IFMT) == type);
}

/* dir/<rel> is not there, not even as a dangling link. */
static int
absent(const char *rel)
{
	struct stat	sb;
	char		p[600];

	at(rel, p, sizeof(p));
	return (lstat(p, &sb) != 0 && errno == ENOENT);
}

/* dir/<rel> is a link to to. */
static int
link_is(const char *rel, const char *to)
{
	char	p[600], got[600];
	ssize_t	l;

	at(rel, p, sizeof(p));
	if ((l = readlink(p, got, sizeof(got) - 1)) < 0)
		return (0);
	got[l] = '\0';
	return (strcmp(got, to) == 0);
}

/* dir/<name>, in a ring of four: a call may name several. */
static const char *
dir_of(const char *name)
{
	static char	ring[4][600];
	static size_t	next;
	char		*p = ring[next++ % 4];

	at(name, p, sizeof(ring[0]));
	return (p);
}

/*
 * kernels_lay of dir/<src> into dir/<mnt>, host the store image's file
 * (-1 none), its stderr caught.
 */
struct lay_args {
	const char	*src, *mnt;
	int		 host;
	const char	*fw;		/* the box's GSP family, or NULL */
};

static int
lay_in(void *arg)
{
	struct lay_args	*l = arg;
	const uint8_t	*pub;
	char		 s[600], m[600];
	size_t		 len;

	at(l->src, s, sizeof(s));
	at(l->mnt, m, sizeof(m));
	if ((pub = appliance_kernel_key(&len)) == NULL)
		return (-1);
	return (kernels_lay(s, m, l->host, pub, len, l->fw));
}

static int
lay(const char *src, const char *mnt, int host, char *buf, size_t cap)
{
	struct lay_args	l = { src, mnt, host, NULL };

	return (caught(lay_in, &l, buf, cap));
}

/* The same, for a box whose card's GSP family is fw. */
static int
lay_fw(const char *src, const char *mnt, const char *fw, char *buf,
    size_t cap)
{
	struct lay_args	l = { src, mnt, -1, fw };

	return (caught(lay_in, &l, buf, cap));
}

/* The entries in the directory path, or -1. */
static ssize_t
entries_of(const char *path)
{
	struct dirent	*de;
	DIR		*d;
	ssize_t		 n = 0;

	if ((d = opendir(path)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		n += strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0;
	(void)closedir(d);
	return (n);
}

/* The inode of dir/<mnt>/KERNELS_DIR/<sha>, or 0 when it is not there. */
static ino_t
ino_of(const char *mnt, const char *sha)
{
	struct stat	sb;
	char		p[700];

	(void)snprintf(p, sizeof(p), "%s/%s/" KERNELS_DIR "/%s", dir, mnt, sha);
	return (lstat(p, &sb) == 0 ? sb.st_ino : 0);
}

/*
 * dir/<mnt>/KERNELS_DIR is the store dir/<rel> names: its index and
 * index.sig byte for byte, each of the n blobs its digest, and nothing
 * else.
 */
static int
store_is(const char *mnt, const char *rel, char (*sha)[SHA256_HEX],
    size_t n)
{
	static const char *const	 f[] = { "index", "index.sig" };
	uint8_t				*a, *b;
	char				 p[700], q[700], hex[SHA256_HEX];
	size_t				 al, bl, i;
	int				 ok = 1;

	for (i = 0; ok && i < 2; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s/" KERNELS_DIR "/%s", dir,
		    mnt, f[i]);
		(void)snprintf(q, sizeof(q), "%s/%s/%s", dir, rel, f[i]);
		a = slurp(p, &al);
		b = slurp(q, &bl);
		ok = a != NULL && b != NULL && al == bl &&
		    memcmp(a, b, al) == 0;
		free(a);
		free(b);
	}
	for (i = 0; ok && i < n; i++) {
		(void)snprintf(p, sizeof(p), "%s/%s/" KERNELS_DIR "/%s", dir,
		    mnt, sha[i]);
		if ((a = slurp(p, &al)) == NULL)
			return (0);
		sha256_hex(a, al, hex);
		free(a);
		ok = strcmp(hex, sha[i]) == 0;
	}
	(void)snprintf(p, sizeof(p), "%s/%s/" KERNELS_DIR, dir, mnt);
	return (ok && entries_of(p) == (ssize_t)n + 2);
}

/*
 * The firmware a run takes without a release (SWM_FIRMWARE): a refresh's,
 * firmware_legs's; "" none.
 */
static char	fw_over[600];
static void	firmware_legs(char *, const char *);

/*
 * Start av with its output to dir/<log>, SWM_RELEASE and SWM_FILL set to
 * dir/<release> and dir/<fill> when named, unset when not; in a process
 * group of its own when group (set by both sides of the fork, so it holds
 * whichever runs first).  Its pid, or -1.
 */
static pid_t
spawn_log(const char *log, const char *release, const char *fill,
    char *const av[], int group)
{
	char	r[512], f[512], l[512];
	pid_t	pid;
	int	fd;

	at(log, l, sizeof(l));
	if (release != NULL)
		at(release, r, sizeof(r));
	if (fill != NULL)
		at(fill, f, sizeof(f));
	if ((pid = fork()) == 0) {
		if (group && setpgid(0, 0) != 0)
			_exit(127);
		if ((fd = open(l, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0)
			_exit(127);
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		(void)unsetenv("SWM_RELEASE");
		(void)unsetenv("SWM_FILL");
		(void)unsetenv("SWM_FIRMWARE");
		if (release != NULL) {
			(void)setenv("SWM_RELEASE", r, 1);
			/* Every install lays the fixture's firmware (fw_fixture). */
			at("fw", r, sizeof(r));
			(void)setenv("SWM_FIRMWARE", r, 1);
		} else if (fw_over[0] != '\0')
			(void)setenv("SWM_FIRMWARE", fw_over, 1);
		if (fill != NULL)
			(void)setenv("SWM_FILL", f, 1);
		execv(av[0], av);
		_exit(127);
	}
	if (pid < 0)
		return (-1);
	/* EACCES: it has exec'd, so its own setpgid ran. */
	if (group && setpgid(pid, pid) != 0 && errno != EACCES) {
		warn("setpgid");
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		return (-1);
	}
	return (pid);
}

/* spawn_log's av, waited for: its exit status, or -1. */
static int
run_log(const char *log, const char *release, const char *fill,
    char *const av[])
{
	pid_t	pid;
	int	st;

	if ((pid = spawn_log(log, release, fill, av, 0)) < 0 ||
	    waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* ---- the root part: `swmtool install' on a loop disk ---- */

static char	swmtool[1024];
/* swmtool's words, as execv's argv takes them. */
static char	w_install[] = "install", w_batch[] = "--batch",
		w_force[] = "--force", w_passwords[] = "--passwords",
		w_dry[] = "--dry-run", w_sys[] = "-S", w_log[] = "--log",
		w_devroot[] = "-D",
		w_upgrade[] = "update-boot", w_esp[] = "--esp",
		w_passwd[] = "passwd",
		w_add[] = "add", w_update[] = "update-root",
		w_repo[] = "--repo",
		w_rw[] = "--rw", w_open[] = "open", w_point[] = "--point",
		w_points[] = "points", w_back[] = "--back",
		w_session[] = "session", w_world[] = "world", w_new[] = "--new",
		w_unlock[] = "unlock", w_firmware[] = "firmware",
		w_refresh[] = "refresh";

/*
 * Run swmtool install --batch [--force] --passwords <pw> [--log dir/<tools>]
 * <answer> with SWM_RELEASE and SWM_FILL set, its own output to dir/<log>;
 * its exit status.
 */
static int
install_log(const char *answer, const char *pw, const char *release,
    const char *fill, const char *log, int force, const char *tools)
{
	char	 a[512], p[512], t[512], *av[10];
	size_t	 n = 0;

	at(answer, a, sizeof(a));
	at(pw, p, sizeof(p));
	av[n++] = swmtool;
	av[n++] = w_install;
	av[n++] = w_batch;
	if (force)
		av[n++] = w_force;
	av[n++] = w_passwords;
	av[n++] = p;
	if (tools != NULL) {
		at(tools, t, sizeof(t));
		av[n++] = w_log;
		av[n++] = t;
	}
	av[n++] = a;
	av[n] = NULL;
	return (run_log(log, release, fill, av));
}

/* install_log with no --log: every tool's output in dir/<log> too. */
static int
install(const char *answer, const char *pw, const char *release,
    const char *fill, const char *log, int force)
{
	return (install_log(answer, pw, release, fill, log, force, NULL));
}

/* Does dir/<log> hold want?  Said when it does not, if loud. */
static int
log_holds(const char *log, const char *want, int loud)
{
	char	 p[512];
	uint8_t	*b;
	size_t	 n;
	int	 ok;

	at(log, p, sizeof(p));
	if ((b = slurp(p, &n)) == NULL)
		return (0);
	ok = strstr((char *)b, want) != NULL;
	if (!ok && loud)
		printf("\n    %s: want '%s', got: %s", log, want, (char *)b);
	free(b);
	return (ok);
}

/* Does dir/<log> hold want: the reason swmtool gave? */
static int
logged(const char *log, const char *want)
{
	return (log_holds(log, want, 1));
}

/* Does dir/<log> hold what it must not? */
static int
logged_quiet(const char *log, const char *what)
{
	return (log_holds(log, what, 0));
}

/*
 * Is dir/<log>'s usage one line, from its "usage:" to its end, starting
 * want, with no parentheses?  Said when not.
 */
static int
usage_one(const char *log, const char *want)
{
	char		 p[600];
	const char	*u, *nl;
	uint8_t		*b;
	size_t		 n;
	int		 ok;

	at(log, p, sizeof(p));
	if ((b = slurp(p, &n)) == NULL)
		return (0);
	ok = (u = strstr((char *)b, "usage:")) != NULL &&
	    strncmp(u, want, strlen(want)) == 0 &&
	    (nl = strchr(u, '\n')) != NULL && nl[1] == '\0' &&
	    strchr(u, '(') == NULL;
	if (!ok)
		printf("    %s: want one line '%s...', got: %s", log, want,
		    (char *)b);
	free(b);
	return (ok);
}

/* Is dir/<log> free of every password?  A log never holds one. */
static int
log_secret_free(const char *log)
{
	size_t	i;

	for (i = 0; i < 4; i++)
		if (logged_quiet(log, passes[i])) {
			printf("\n    %s holds a password", log);
			return (0);
		}
	return (!logged_quiet(log, "seven77"));
}

/* Is the disk as it was: its first MiB zeros? */
static int
untouched(const char *disk)
{
	uint8_t	buf[65536];
	size_t	off, i;
	int	fd, ok = 1;

	if ((fd = open(disk, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	for (off = 0; ok && off < (1 << 20); off += sizeof(buf)) {
		if (pread(fd, buf, sizeof(buf), (off_t)off) !=
		    (ssize_t)sizeof(buf))
			ok = 0;
		for (i = 0; ok && i < sizeof(buf); i++)
			if (buf[i] != 0)
				ok = 0;
	}
	(void)close(fd);
	return (ok);
}

/* Is each directory of rel under top, down to rel itself, 0755?  Said. */
static int
made_0755(const char *top, const char *rel)
{
	struct stat	sb;
	char		p[PATH_MAX];
	size_t		i, n;
	int		r;

	r = snprintf(p, sizeof(p), "%s/%s", top, rel);
	if (r < 0 || (size_t)r >= sizeof(p))
		return (0);
	n = (size_t)r;
	for (i = strlen(top) + 1; i <= n; i++) {
		if (p[i] != '/' && p[i] != '\0')
			continue;
		p[i] = '\0';
		r = lstat(p, &sb) == 0 && S_ISDIR(sb.st_mode) &&
		    (sb.st_mode & 07777) == 0755;
		if (!r) {
			printf("\n    %s: not a 0755 directory", p);
			return (0);
		}
		if (i < n)
			p[i] = '/';
	}
	return (1);
}

/*
 * Block device name's sysfs file f (a partition's: its disk's) into buf.
 * 0, or -1.
 */
static int
sys_read(const char *name, const char *f, char *buf, size_t len)
{
	char	 p[600];
	FILE	*fp;
	int	 rc = -1;

	(void)snprintf(p, sizeof(p), "/sys/class/block/%s/%s", name, f);
	if ((fp = fopen(p, "r")) == NULL) {
		(void)snprintf(p, sizeof(p), "/sys/class/block/%s/../%s", name,
		    f);
		fp = fopen(p, "r");
	}
	if (fp == NULL)
		return (-1);
	if (fgets(buf, (int)len, fp) != NULL) {
		buf[strcspn(buf, "\n")] = '\0';
		rc = 0;
	}
	(void)fclose(fp);
	return (rc);
}

static int	dev_ours(const char *, int);

/*
 * Loop device name (loopN, loopNpM) on a file of this run's: by its path,
 * in dir; or by the file system it is on, the box's /tmp or a mapping of
 * the run's (a mount a swmtool holds in a namespace of its own has no path
 * from here).
 */
static int
loop_ours(const char *name, int depth)
{
	struct loop_info64	 li;
	struct stat		 sb;
	char			 p[600], dev[64];
	ssize_t			 r;
	size_t			 n;
	int			 fd, rc;

	if (sys_read(name, "loop/backing_file", p, sizeof(p)) != 0)
		return (0);
	if (strncmp(p, dir, strlen(dir)) == 0 && p[strlen(dir)] == '/')
		return (1);
	/* A partition's disk: loop1p2 is loop1's. */
	n = 4 + strspn(name + 4, "0123456789");
	(void)snprintf(dev, sizeof(dev), "/dev/%.*s", (int)n, name);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	rc = ioctl(fd, LOOP_GET_STATUS64, &li);
	(void)close(fd);
	if (rc != 0)
		return (0);
	if (stat("/tmp", &sb) == 0 && sb.st_dev == (dev_t)li.lo_device)
		return (1);
	/* A block device's: /sys/dev/block/M:m links to its name. */
	(void)snprintf(dev, sizeof(dev), "/sys/dev/block/%u:%u",
	    major((dev_t)li.lo_device), minor((dev_t)li.lo_device));
	if ((r = readlink(dev, p, sizeof(p) - 1)) <= 0)
		return (0);
	p[r] = '\0';
	return (dev_ours(strrchr(p, '/') != NULL ? strrchr(p, '/') + 1 : p,
	    depth));
}

/*
 * Block device name (loopN, loopNpM, dm-N) this run's: a loop on a file
 * of the run's (loop_ours), or a mapping on one.  Loops and mappings are
 * the kernel's, every run's: a run counts its own.
 */
static int
dev_ours(const char *name, int depth)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[600];
	int		 ours = 0;

	if (depth > 8)
		return (0);
	if (strncmp(name, "loop", 4) == 0)
		return (loop_ours(name, depth + 1));
	(void)snprintf(p, sizeof(p), "/sys/class/block/%s/slaves", name);
	if ((d = opendir(p)) == NULL)
		return (0);
	while (!ours && (de = readdir(d)) != NULL)
		ours = de->d_name[0] != '.' && dev_ours(de->d_name, depth + 1);
	(void)closedir(d);
	return (ours);
}

/*
 * This run's block devices whose name starts with kind (loop, dm-) and,
 * for a mapping, whose mapping name starts with a prefix of pre (NULL:
 * any).  -1 on error.
 */
static int
count_ours(const char *kind, const char *const *pre)
{
	struct dirent	*de;
	DIR		*d;
	char		 name[160];
	int		 i, n = 0, hit;

	if ((d = opendir("/sys/block")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, kind, strlen(kind)) != 0 ||
		    !dev_ours(de->d_name, 0))
			continue;
		hit = pre == NULL;
		for (i = 0; !hit && pre[i] != NULL; i++)
			hit = sys_read(de->d_name, "dm/name", name,
			    sizeof(name)) == 0 &&
			    strncmp(name, pre[i], strlen(pre[i])) == 0;
		n += hit;
	}
	(void)closedir(d);
	return (n);
}

/* No provision mapping of this run's. */
static int
no_mappers(void)
{
	static const char *const	pre[] = { "swmimg-", "swmdata-",
	    "swmfill-", NULL };

	return (count_ours("dm-", pre) == 0);
}

/* Unwrap <esp>/keys.wrap with (user, pass); 0 and master, or -1. */
static int
unwrap(const char *esp, const char *user, const char *pass,
    uint8_t master[KEYS_MASTER_LEN])
{
	struct keys_wrap	 kw;
	char			 p[600];
	uint8_t			*buf;
	size_t			 len;
	int			 rc = -1;

	(void)snprintf(p, sizeof(p), "%s/%s", esp, PROVISION_WRAP_NAME);
	if ((buf = slurp(p, &len)) == NULL)
		return (-1);
	if (keys_deserialize(&kw, buf, len) == 0 &&
	    keys_unwrap(&kw, user, pass, master) >= 0)
		rc = 0;
	free(buf);
	explicit_bzero(&kw, sizeof(kw));
	return (rc);
}

/*
 * The image name conf gives key[world] ("session_image", "session_home"),
 * into out; 0 if it names one as label_new makes them, else -1.
 */
static int
conf_label(const char *conf, const char *key, const char *world, char *out,
    size_t cap)
{
	char		 want[128];
	const char	*p;
	size_t		 n;

	(void)snprintf(want, sizeof(want), "%s[%s]\t= /swmdata/images/", key,
	    world);
	if ((p = strstr(conf, want)) == NULL)
		return (-1);
	p += strlen(want);
	n = strcspn(p, "\n");
	if (n >= cap)
		return (-1);
	memcpy(out, p, n);
	out[n] = '\0';
	return (label_is_new(out) ? 0 : -1);
}

/* Open the blob kind/user under master on esp into out; its length, -1. */
static ssize_t
open_blob(const char *esp, const uint8_t master[KEYS_MASTER_LEN], int kind,
    const char *user, uint8_t *out, size_t cap)
{
	char	 name[KEYS_BLOB_NAME_LEN + 1], p[600];
	uint8_t	*blob, *pt;
	size_t	 len, ptlen;
	ssize_t	 rc = -1;

	if (keys_blob_name(master, kind, user, name) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", esp, name);
	if ((blob = slurp(p, &len)) == NULL)
		return (-1);
	if (keys_blob_open(master, name, blob, len, &pt, &ptlen) == 0 &&
	    ptlen <= cap) {
		memcpy(out, pt, ptlen);
		rc = (ssize_t)ptlen;
	}
	explicit_bzero(blob, len);
	free(blob);
	return (rc);
}

/* ---- the boot update, upgrade_boot on an ESP directory ---- */

/* The version and date of the boot images an update test lays down. */
#define UP_VERSION	5U
#define UP_DATE		1790000000ULL
/* The one time an update gives the ESP: whole, even seconds. */
#define UP_STAMP	1790001234
/* A signed image here: a payload of 4096 bytes and its prefix. */
#define UP_IMG_MAX	8192

/*
 * The release an update takes, one version past the ESP's, and the same
 * not signed by the release key: laid once a run, for update-boot's leg
 * and swmtool update-boot's.
 */
static void
releases_up(void)
{
	static int	laid;

	if (laid)
		return;
	laid = 1;
	release_of("r6", 0, UP_VERSION + 1, UP_DATE, "");
	release_of("r6bad", 1, UP_VERSION + 1, UP_DATE, "");
}

/* A line esp_at adds to slot esp_conf_slot's config (a test's), or NULL. */
static const char	*esp_conf_extra;
static size_t		 esp_conf_slot;

/*
 * An ESP at dir/<name>, laid by the provisioner (mkkeys -m): the A/B
 * world, marco and marcob, each slot's boot image a payload of its own
 * signed at version and date; with decoy, a world of one slot beside it.
 * env (a shell prefix) is set for mkkeys: its negative controls.  0, or
 * -1.
 */
static int
esp_at(const char *name, unsigned int version, unsigned long long date,
    int decoy, const char *env)
{
	static const char *const	who[3] = { "marco", "marcob", "decoy" };
	char				d[512], cfg[512], pa[600], pb[600];
	char				p[700], cmd[4096], line[256];
	uint8_t				raw[4096];
	size_t				i, k;

	at("upcfg", cfg, sizeof(cfg));
	(void)mkdir(cfg, 0755);
	for (k = 0; k < 3; k++) {
		(void)snprintf(p, sizeof(p), "%s/%s.conf", cfg, who[k]);
		(void)snprintf(line, sizeof(line), "%s%s", k == 2 ?
		    "session_default = orchid\n" : "session_default = ab\n",
		    k == esp_conf_slot && esp_conf_extra != NULL ?
		    esp_conf_extra : "");
		puts_to(p, line, 0644);
		(void)snprintf(p, sizeof(p), "%s/%s.fstab", cfg, who[k]);
		puts_to(p, "LABEL=swmdata /swmdata xfs rw,noexec,crypt\n",
		    0644);
		(void)snprintf(p, sizeof(p), "%s/%s.hostname", cfg, who[k]);
		puts_to(p, k == 1 ? "orchardb\n" : "orchard\n", 0644);
	}
	at(name, d, sizeof(d));
	if (mkdir(d, 0755) != 0)
		return (-1);
	(void)snprintf(pa, sizeof(pa), "%s.pa", d);
	(void)snprintf(pb, sizeof(pb), "%s.pb", d);
	for (i = 0; i < sizeof(raw); i++)
		raw[i] = (uint8_t)(i * 7 + 1);
	put(pa, raw, sizeof(raw), 0644);
	for (i = 0; i < sizeof(raw); i++)
		raw[i] = (uint8_t)(i * 11 + 3);
	put(pb, raw, sizeof(raw), 0644);
	(void)snprintf(cmd, sizeof(cmd), "%s SWM_IMAGE_VERSION=%u "
	    "SWM_IMAGE_DATE=%llu SWM_CONFDIR='%s' SWM_WPASS1='%s' "
	    "SWM_WPASS2='%s' SWM_WPASS3='%s' '%s/mkkeys' -m '%s/keys.wrap' "
	    "'%s' marco,marcob '%s,%s'%s%s%s >/dev/null 2>&1", env, version,
	    date, cfg, passes[0], passes[1], passes[3], bindir, d, d, pa, pb,
	    decoy ? " decoy '" : "", decoy ? pa : "", decoy ? "'" : "");
	return (system(cmd) == 0 ? 0 : -1);
}

/* An update of dir/<esp> with dir/<rel>'s release, run by up_run. */
struct up {
	const char	*esp;
	const char	*rel;
	const char	*stub;		/* a release dir whose stub goes too, or NULL */
	const char	*user[2];	/* user[1] NULL: B's left empty */
	const char	*pass[2];
	int		 downgrade;
	time_t		 stamp;		/* 0: UP_STAMP */
	int		 wiped;		/* after: both passwords zeroed */
};

/* upgrade_boot of u, on the ESP opened as a directory. */
static int
up_run(void *arg)
{
	struct up		*u = arg;
	struct upgrade_in	 in;
	struct keys_image_hdr	 h, hs;
	char			 e[512], d[512], r[600], pw[2][160];
	uint8_t			*img, *stub = NULL;
	size_t			 len, slen, k;
	int			 fd, rc, test;

	at(u->esp, e, sizeof(e));
	at(u->rel, d, sizeof(d));
	(void)snprintf(r, sizeof(r), "%s/%s", d, APPLIANCE_IMAGE);
	if ((img = slurp(r, &len)) == NULL)
		return (-1);
	memset(&in, 0, sizeof(in));
	in.release_pk = appliance_release_key(&test);
	in.image = img;
	in.imagelen = len;
	if (u->stub != NULL) {
		at(u->stub, d, sizeof(d));
		(void)snprintf(r, sizeof(r), "%s/%s", d, APPLIANCE_STUB_SIGNED);
		if ((stub = slurp(r, &slen)) == NULL ||
		    provision_image_bad(in.release_pk, img, len, &h,
		    KEYS_HANDOFF_VERSION) != NULL ||
		    upgrade_stub_bad(in.release_pk, &h, stub, slen, &hs) !=
		    NULL) {
			free(img);
			free(stub);
			return (-1);
		}
		in.stub = stub + KEYS_IMAGE_PREFIX_LEN;
		in.stublen = (size_t)hs.image_len;
	}
	in.nslot = u->user[1] == NULL ? 1 : 2;
	memset(pw, 0, sizeof(pw));
	for (k = 0; k < (size_t)in.nslot; k++) {
		(void)snprintf(pw[k], sizeof(pw[k]), "%s", u->pass[k]);
		in.user[k] = u->user[k];
		in.pass[k] = pw[k];
	}
	in.downgrade = u->downgrade;
	in.stamp.tv_sec = u->stamp != 0 ? u->stamp : UP_STAMP;
	if ((fd = open(e, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		err(1, "%s", e);
	rc = upgrade_boot(fd, &in);
	(void)close(fd);
	u->wiped = pw[0][0] == '\0' && pw[1][0] == '\0';
	free(img);
	free(stub);
	return (rc);
}

/*
 * dir/<esp> whole, sorted: each entry's name, type, size and modify time,
 * and a file's bytes; not the directory's own (a FAT root keeps none).
 * Its length in *n; caller frees.
 */
static char *
snap(const char *esp, size_t *n)
{
	struct dirent	**nl;
	struct stat	  sb;
	char		  d[512], p[800], *buf = NULL;
	uint8_t		 *b;
	size_t		  bl;
	FILE		 *f;
	int		  k, i;

	at(esp, d, sizeof(d));
	if ((k = scandir(d, &nl, NULL, alphasort)) < 0 ||
	    (f = open_memstream(&buf, n)) == NULL)
		err(1, "snap %s", d);
	for (i = 0; i < k; i++) {
		if (strcmp(nl[i]->d_name, ".") == 0 ||
		    strcmp(nl[i]->d_name, "..") == 0) {
			free(nl[i]);
			continue;
		}
		(void)snprintf(p, sizeof(p), "%s/%s", d, nl[i]->d_name);
		if (lstat(p, &sb) != 0)
			err(1, "%s", p);
		fprintf(f, "%s %o %lld %lld.%09ld\n", nl[i]->d_name,
		    (unsigned int)sb.st_mode, (long long)sb.st_size,
		    (long long)sb.st_mtim.tv_sec, sb.st_mtim.tv_nsec);
		if (S_ISREG(sb.st_mode) && (b = slurp(p, &bl)) != NULL) {
			(void)fwrite(b, 1, bl, f);
			free(b);
		}
		free(nl[i]);
	}
	free(nl);
	if (fclose(f) != 0)
		err(1, "snap");
	return (buf);
}

/*
 * upgrade_boot of u refused, saying want and neither username; the ESP
 * as it was, contents and times; both passwords wiped.
 */
static int
up_refused(struct up *u, const char *want, char *buf, size_t cap)
{
	char	*s0, *s1;
	size_t	 n0, n1;
	int	 ok;

	s0 = snap(u->esp, &n0);
	ok = caught(up_run, u, buf, cap) != 0 && strstr(buf, want) != NULL &&
	    strstr(buf, "marco") == NULL && strstr(buf, "decoy") == NULL &&
	    u->wiped;
	s1 = snap(u->esp, &n1);
	if (!(ok = ok && n0 == n1 && memcmp(s0, s1, n0) == 0))
		printf("\n    want '%s', got: %s", want, buf);
	free(s0);
	free(s1);
	return (ok);
}

/* A password change of dir/<esp>, run by chpw_run. */
struct chpw {
	const char	*esp;
	const char	*user;
	const char	*old;
	const char	*new;
	time_t		 stamp;		/* 0: UP_STAMP */
	long		 deny;		/* __NR_* failing EIO: a child's */
	int		 wiped;		/* after: both passwords zeroed */
};

/*
 * renameat(2)'s number as the libc calls it: renameat2 where the kernel
 * has no renameat.
 */
#ifdef __NR_renameat
#define RENAME_NR	__NR_renameat
#else
#define RENAME_NR	__NR_renameat2
#endif

/*
 * From here on, system call nr on fd, its first argument, fails EIO in
 * this process and its children: fsync of the ESP's directory, which
 * provision_replace_at syncs only after its rename, or its rename.  The
 * fd is the low word of args[0] (little-endian).  0, or -1.
 */
static int
deny_on(long nr, int fd)
{
	struct sock_filter	f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned int)nr, 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
		    offsetof(struct seccomp_data, args[0])),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned int)fd, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EIO),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog	prog = { sizeof(f) / sizeof(f[0]), f };

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return (-1);
	return (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog));
}

/* upgrade_passwd of p, on the ESP opened as a directory. */
static int
chpw_run(void *arg)
{
	struct chpw		*p = arg;
	struct upgrade_passwd_in in;
	char			 e[512], old[160], new[160];
	int			 fd, rc;

	at(p->esp, e, sizeof(e));
	(void)snprintf(old, sizeof(old), "%s", p->old);
	(void)snprintf(new, sizeof(new), "%s", p->new);
	memset(&in, 0, sizeof(in));
	in.user = p->user;
	in.oldpass = old;
	in.newpass = new;
	in.stamp.tv_sec = p->stamp != 0 ? p->stamp : UP_STAMP;
	if ((fd = open(e, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		err(1, "%s", e);
	if (p->deny != 0 && deny_on(p->deny, fd) != 0)
		err(1, "deny a call");
	rc = upgrade_passwd(fd, &in);
	(void)close(fd);
	p->wiped = old[0] == '\0' && new[0] == '\0';
	return (rc);
}

/*
 * upgrade_passwd of p refused, saying want and no username; the ESP as it
 * was, contents and times; both passwords wiped.
 */
static int
chpw_refused(struct chpw *p, const char *want, char *buf, size_t cap)
{
	char	*s0, *s1;
	size_t	 n0, n1;
	int	 ok;

	s0 = snap(p->esp, &n0);
	ok = caught(chpw_run, p, buf, cap) != 0 && strstr(buf, want) != NULL &&
	    strstr(buf, "marco") == NULL && p->wiped;
	s1 = snap(p->esp, &n1);
	if (!(ok = ok && n0 == n1 && memcmp(s0, s1, n0) == 0))
		printf("\n    want '%s', got: %s", want, buf);
	free(s0);
	free(s1);
	return (ok);
}

/*
 * upgrade_passwd of p in a child, system call nr on the ESP's fd failing
 * (deny_on): refused, saying want and no username; both passwords wiped.
 * The ESP is the caller's to look at.
 */
static int
chpw_denied(struct chpw *p, long nr, const char *want)
{
	char	buf[4096];
	pid_t	pid;
	int	st, ok;

	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		p->deny = nr;
		ok = caught(chpw_run, p, buf, sizeof(buf)) != 0 && p->wiped &&
		    strstr(buf, want) != NULL && strstr(buf, "marco") == NULL;
		if (!ok)
			printf("\n    want '%s', got: %s", want, buf);
		(void)fflush(stdout);
		_exit(ok ? 0 : 1);
	}
	return (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

/*
 * dir/<esp> opened and locked as an update locks the ESP (flock, LOCK_EX):
 * another update running.  Its fd, to close; -1.
 */
static int
esp_held(const char *esp)
{
	char	e[512];
	int	fd;

	at(esp, e, sizeof(e));
	if ((fd = open(e, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return (-1);
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

/* What an A/B ESP holds, read the stub's way, before or after an update. */
struct up_state {
	uint8_t	wrap[KEYS_WRAP_WIRE_LEN + 1];
	size_t	wraplen;
	uint8_t	boot[2][UP_IMG_MAX];
	ssize_t	bootlen[2];
	uint8_t	cfg[2][KEYS_CONFIG_MAX];
	ssize_t	cfglen[2];
};

/* s of dir/<esp>, opened with marco's credential.  0, or -1. */
static int
up_state_of(const char *esp, struct up_state *s)
{
	uint8_t	 master[KEYS_MASTER_LEN], *w;
	char	 e[512], p[600];
	size_t	 k;
	int	 rc = -1;

	/* Whole, its bytes past each length too: up_one_done compares it. */
	memset(s, 0, sizeof(*s));
	at(esp, e, sizeof(e));
	(void)snprintf(p, sizeof(p), "%s/%s", e, PROVISION_WRAP_NAME);
	if ((w = slurp(p, &s->wraplen)) == NULL ||
	    s->wraplen > sizeof(s->wrap)) {
		free(w);
		return (-1);
	}
	memcpy(s->wrap, w, s->wraplen);
	free(w);
	if (unwrap(e, users[0], passes[0], master) != 0)
		return (-1);
	for (k = 0; k < 2; k++) {
		s->bootlen[k] = open_blob(e, master, KEYS_BLOB_BOOT, users[k],
		    s->boot[k], sizeof(s->boot[k]));
		s->cfglen[k] = open_blob(e, master, KEYS_BLOB_CONFIG,
		    users[k], s->cfg[k], sizeof(s->cfg[k]));
		if (s->bootlen[k] <= 0 || s->cfglen[k] <= 0)
			goto out;
	}
	rc = 0;
out:
	explicit_bzero(master, sizeof(master));
	return (rc);
}

/*
 * An update of an ESP with dir/<rel>'s release, its state was before and
 * is after: A boots the release, B A's old boot image; each config's
 * files are as they were, its boot field its new image's header digest;
 * keys.wrap as it was.  Said when not.
 */
static int
up_done(const struct up_state *was, const struct up_state *is,
    const char *rel)
{
	struct keys_config	 c0, c1;
	uint8_t			 dg[KEYS_IMAGE_SHA_LEN], *img;
	char			 d[512], r[600];
	size_t			 len, k, f;
	int			 ok;

	at(rel, d, sizeof(d));
	(void)snprintf(r, sizeof(r), "%s/%s", d, APPLIANCE_IMAGE);
	if ((img = slurp(r, &len)) == NULL)
		return (0);
	ok = was->wraplen == is->wraplen &&
	    memcmp(was->wrap, is->wrap, was->wraplen) == 0;
	if (!ok)
		printf("\n    keys.wrap changed");
	if (ok && ((size_t)is->bootlen[0] != len ||
	    memcmp(is->boot[0], img, len) != 0)) {
		printf("\n    A's boot image is not the release");
		ok = 0;
	}
	if (ok && (is->bootlen[1] != was->bootlen[0] ||
	    memcmp(is->boot[1], was->boot[0], (size_t)was->bootlen[0]) != 0)) {
		printf("\n    B's boot image is not A's old one");
		ok = 0;
	}
	for (k = 0; ok && k < 2; k++) {
		if (keys_config_parse(was->cfg[k], (size_t)was->cfglen[k],
		    &c0) != 0 || keys_config_parse(is->cfg[k],
		    (size_t)is->cfglen[k], &c1) != 0 ||
		    keys_image_hdr_digest(is->boot[k], (size_t)is->bootlen[k],
		    dg) != 0) {
			ok = 0;
			break;
		}
		for (f = 0; f < KEYS_CONFIG_NFILES; f++)
			if (c0.len[f] != c1.len[f] || memcmp(c0.f[f], c1.f[f],
			    c0.len[f]) != 0)
				ok = 0;
		if (!ok)
			printf("\n    slot %zu's config files changed", k);
		if (ok && (c1.len[KEYS_CONFIG_BOOT] != sizeof(dg) ||
		    memcmp(c1.f[KEYS_CONFIG_BOOT], dg, sizeof(dg)) != 0)) {
			printf("\n    slot %zu's config names another", k);
			ok = 0;
		}
	}
	free(img);
	return (ok);
}

/*
 * An update of one slot, user's (pass its password), with dir/<rel>'s
 * release: user's boot image is the release and its config its files as
 * they were, its boot field the release's header digest; ab_was and ab_is,
 * the A/B world's slots before and after, byte for byte one.  Said when
 * not.
 */
static int
up_one_done(const char *esp, const char *user, const char *pass,
    const struct up_state *ab_was, const struct up_state *ab_is,
    const uint8_t *cfg_was, ssize_t cfglen_was, const char *rel)
{
	static uint8_t		 boot[UP_IMG_MAX], cfg[KEYS_CONFIG_MAX];
	struct keys_config	 c0, c1;
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 dg[KEYS_IMAGE_SHA_LEN], *img;
	char			 e[512], d[512], r[600];
	ssize_t			 bl, cl;
	size_t			 len, f;
	int			 ok = 1;

	at(rel, d, sizeof(d));
	(void)snprintf(r, sizeof(r), "%s/%s", d, APPLIANCE_IMAGE);
	at(esp, e, sizeof(e));
	if ((img = slurp(r, &len)) == NULL || unwrap(e, user, pass,
	    master) != 0) {
		free(img);
		return (0);
	}
	bl = open_blob(e, master, KEYS_BLOB_BOOT, user, boot, sizeof(boot));
	cl = open_blob(e, master, KEYS_BLOB_CONFIG, user, cfg, sizeof(cfg));
	explicit_bzero(master, sizeof(master));
	if (bl < 0 || (size_t)bl != len || memcmp(boot, img, len) != 0) {
		printf("\n    its boot image is not the release");
		ok = 0;
	}
	if (ok && (cl < 0 || keys_config_parse(cfg_was, (size_t)cfglen_was,
	    &c0) != 0 || keys_config_parse(cfg, (size_t)cl, &c1) != 0 ||
	    keys_image_hdr_digest(boot, (size_t)bl, dg) != 0)) {
		printf("\n    its config does not open");
		ok = 0;
	}
	for (f = 0; ok && f < KEYS_CONFIG_NFILES; f++)
		if (c0.len[f] != c1.len[f] || memcmp(c0.f[f], c1.f[f],
		    c0.len[f]) != 0) {
			printf("\n    its config's files changed");
			ok = 0;
		}
	if (ok && (c1.len[KEYS_CONFIG_BOOT] != sizeof(dg) ||
	    memcmp(c1.f[KEYS_CONFIG_BOOT], dg, sizeof(dg)) != 0)) {
		printf("\n    its config names another boot image");
		ok = 0;
	}
	if (ok && ab_was != NULL && memcmp(ab_was, ab_is,
	    sizeof(*ab_was)) != 0) {
		printf("\n    the A/B world changed");
		ok = 0;
	}
	free(img);
	return (ok);
}

/* s with its two slots the other way round: B's read as A's. */
static void
up_swap(struct up_state *s)
{
	static struct up_state	t;
	size_t			k;

	t = *s;
	for (k = 0; k < 2; k++) {
		memcpy(s->boot[k], t.boot[1 - k], sizeof(s->boot[k]));
		s->bootlen[k] = t.bootlen[1 - k];
		memcpy(s->cfg[k], t.cfg[1 - k], sizeof(s->cfg[k]));
		s->cfglen[k] = t.cfglen[1 - k];
	}
	explicit_bzero(&t, sizeof(t));
}

/* The files an update test's ESP holds, at most. */
#define UP_FILES	64

/* Two names, as provision_stamp_tree sorts them. */
static int
name_sort(const struct dirent **a, const struct dirent **b)
{
	return (strcmp((*a)->d_name, (*b)->d_name));
}

/*
 * The creation time (statx btime) of each regular file under top, walked
 * as provision_stamp_tree walks: a directory's names in order, one
 * entered where its name sorts.  Into bt from *n, at most max.  0, or -1
 * (a file with no creation time, or more than max).
 */
static int
btimes(const char *top, struct statx_timestamp *bt, size_t max, size_t *n)
{
	struct dirent	**nl;
	struct statx	  sx;
	char		  p[1024];
	int		  k, i, rc = 0;

	if ((k = scandir(top, &nl, NULL, name_sort)) < 0)
		return (-1);
	for (i = 0; i < k; i++) {
		if (rc == 0 && strcmp(nl[i]->d_name, ".") != 0 &&
		    strcmp(nl[i]->d_name, "..") != 0) {
			(void)snprintf(p, sizeof(p), "%s/%s", top,
			    nl[i]->d_name);
			if (statx(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, STATX_TYPE |
			    STATX_BTIME, &sx) != 0)
				rc = -1;
			else if (S_ISDIR(sx.stx_mode))
				rc = btimes(p, bt, max, n);
			else if ((sx.stx_mask & STATX_BTIME) == 0 || *n >= max)
				rc = -1;
			else
				bt[(*n)++] = sx.stx_btime;
		}
		free(nl[i]);
	}
	free(nl);
	return (rc);
}

/* Is a later than b? */
static int
bt_after(const struct statx_timestamp *a, const struct statx_timestamp *b)
{
	return (a->tv_sec > b->tv_sec || (a->tv_sec == b->tv_sec &&
	    a->tv_nsec > b->tv_nsec));
}

/* Are n creation times in the walk's order: none before the one before? */
static int
bt_in_order(const struct statx_timestamp *bt, size_t n)
{
	size_t	k;

	for (k = 1; k < n; k++)
		if (bt_after(&bt[k - 1], &bt[k])) {
			printf("\n    file %zu born before the one walked "
			    "before it", k);
			return (0);
		}
	return (1);
}

/*
 * An ESP's files, their creation times was (n) before an update and is
 * (m) after: one to one, each born again after it was, in the walk's
 * order.  Said when not.
 */
static int
reborn(const struct statx_timestamp *was, size_t n,
    const struct statx_timestamp *is, size_t m)
{
	size_t	k;

	if (n != m || n == 0) {
		printf("\n    %zu files, then %zu", n, m);
		return (0);
	}
	for (k = 0; k < n; k++)
		if (!bt_after(&is[k], &was[k])) {
			printf("\n    file %zu not born again", k);
			return (0);
		}
	return (bt_in_order(is, m));
}

/* A device path: "/dev/" and a 255-byte name. */
#define LABEL_DEV_MAX	300

/* The one partition labelled the installer's ESP, into arg (LABEL_DEV_MAX). */
static int
esp_by_label(void *arg)
{
	return (dom0_label_dev("update-boot", INSTALL_LABEL_ESP,
	    DOM0_LABEL_VFAT, NULL, 0, arg, LABEL_DEV_MAX));
}

/* Does dir/<esp> hold a name ending ".new"? */
static int
has_new(const char *esp)
{
	struct dirent	*de;
	char		 d[512];
	DIR		*dp;
	size_t		 n;
	int		 found = 0;

	at(esp, d, sizeof(d));
	if ((dp = opendir(d)) == NULL)
		return (1);
	while ((de = readdir(dp)) != NULL)
		if ((n = strlen(de->d_name)) > 4 &&
		    strcmp(de->d_name + n - 4, ".new") == 0)
			found = 1;
	(void)closedir(dp);
	return (found);
}

/*
 * The name of slot k's blob kind on dir/<esp>, from marco's credential,
 * into out; 0, or -1.
 */
static int
up_blob_name(const char *esp, int kind, size_t k, char *out)
{
	uint8_t	master[KEYS_MASTER_LEN];
	char	e[512];
	int	rc;

	at(esp, e, sizeof(e));
	rc = unwrap(e, users[0], passes[0], master) == 0 &&
	    keys_blob_name(master, kind, users[k], out) == 0 ? 0 : -1;
	explicit_bzero(master, sizeof(master));
	return (rc);
}

/*
 * A one-shot http server on 127.0.0.1: its port into *port; the child
 * answers one request with dir/<file>, 200, or with a 302 to loc when
 * loc is not NULL (file is not read), and exits.  Its pid, or -1.
 */
static pid_t
serve_once(const char *file, const char *loc, int *port)
{
	struct sockaddr_in	sin;
	socklen_t		sl = sizeof(sin);
	char			p[600], req[4096], hdr[256];
	uint8_t			*body = NULL;
	size_t			blen = 0, got = 0;
	ssize_t			r;
	pid_t			pid;
	int			s, c, one = 1;

	at(file, p, sizeof(p));
	if (loc == NULL && (body = slurp(p, &blen)) == NULL)
		return (-1);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(s, 1) != 0 ||
	    getsockname(s, (struct sockaddr *)&sin, &sl) != 0)
		err(1, "serve_once");
	*port = ntohs(sin.sin_port);
	(void)fflush(stdout);
	if ((pid = fork()) != 0) {
		(void)close(s);
		free(body);
		return (pid);
	}
	/* Not the test's watchdog: a server never asked just goes. */
	(void)signal(SIGALRM, SIG_DFL);
	(void)alarm(30);
	if ((c = accept(s, NULL, NULL)) < 0)
		_exit(1);
	while (got < sizeof(req) - 1 && (r = read(c, req + got,
	    sizeof(req) - 1 - got)) > 0) {
		got += (size_t)r;
		req[got] = '\0';
		if (strstr(req, "\r\n\r\n") != NULL)
			break;
	}
	if (loc != NULL)
		(void)snprintf(hdr, sizeof(hdr), "HTTP/1.0 302 Found\r\n"
		    "Location: %s\r\nContent-Length: 0\r\n\r\n", loc);
	else
		(void)snprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\n"
		    "Content-Length: %zu\r\n\r\n", blen);
	if (write(c, hdr, strlen(hdr)) != (ssize_t)strlen(hdr) ||
	    (blen > 0 && write(c, body, blen) != (ssize_t)blen))
		_exit(1);
	(void)close(c);
	_exit(0);
}

/*
 * Did serve_once's child pid answer and exit 0?  One still waiting is
 * killed: the client never asked.
 */
static int
served(pid_t pid)
{
	int	st, k;

	for (k = 0; k < 50; k++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			return (WIFEXITED(st) && WEXITSTATUS(st) == 0);
		(void)usleep(100000);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	return (0);
}

/*
 * swmtool update-boot's words uv, their release (uv[6]) the URL of dir/<rel>'s
 * image, served once: its output in dir/<log>.  With hop, the URL asked
 * is a second server's that redirects to it (as a release download host
 * does).  1 if it exited 3 (refused before writing) and each server was
 * asked.
 */
static int
fetched(const char *rel, const char *log, char *uv[], int hop)
{
	char	f[600], url[128], to[128];
	pid_t	srv, fwd = -1;
	int	port, rc, ok;

	(void)snprintf(f, sizeof(f), "%s/%s", rel, APPLIANCE_IMAGE);
	if ((srv = serve_once(f, NULL, &port)) < 0)
		return (0);
	(void)snprintf(url, sizeof(url), "http://127.0.0.1:%d/%s", port,
	    APPLIANCE_IMAGE);
	if (hop) {
		(void)snprintf(to, sizeof(to), "%s", url);
		if ((fwd = serve_once(f, to, &port)) < 0) {
			(void)served(srv);
			return (0);
		}
		(void)snprintf(url, sizeof(url), "http://127.0.0.1:%d/dl/%s",
		    port, APPLIANCE_IMAGE);
	}
	uv[6] = url;
	rc = run_log(log, NULL, NULL, uv);
	/* Each server reaped, asked or not. */
	ok = fwd < 0 || served(fwd);
	ok = served(srv) && ok;
	return (ok && rc == INSTALL_EXIT_UNWRITTEN);
}

/*
 * swmtool update-boot's words uv, their release (uv[6]) a URL on 127.0.0.1
 * that takes the connection and never answers: while it waits, is its
 * /proc entry root's (up to 10 s)?  Then the listener goes, the fetch
 * fails and it exits 1, its output in dir/<log>.  1 if it was root's
 * (or we are root, when every entry is) and it failed so.
 */
static int
stall_dumpable(const char *log, char *uv[])
{
	struct sockaddr_in	sin;
	struct stat		sb;
	socklen_t		sl = sizeof(sin);
	char			url[128], pp[64];
	pid_t			pid;
	int			s, k, st, root = 0, gone = 0;

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(s, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
	    listen(s, 1) != 0 ||
	    getsockname(s, (struct sockaddr *)&sin, &sl) != 0)
		err(1, "stall_dumpable");
	(void)snprintf(url, sizeof(url), "http://127.0.0.1:%d/%s",
	    ntohs(sin.sin_port), APPLIANCE_IMAGE);
	uv[6] = url;
	if ((pid = spawn_log(log, NULL, NULL, uv, 0)) < 0)
		err(1, "spawn");
	/*
	 * A file of it (the directory keeps its uid), while it lives: a
	 * process gone (a zombie has no mm) shows root's too.  Not ours is
	 * root's: in a user namespace that leaves root unmapped it shows
	 * as the overflow uid, not 0.
	 */
	(void)snprintf(pp, sizeof(pp), "/proc/%ld/stat", (long)pid);
	for (k = 0; k < 100 && !root && !gone; k++) {
		root = stat(pp, &sb) == 0 && sb.st_uid != geteuid();
		if ((gone = waitpid(pid, &st, WNOHANG) == pid))
			root = 0;
		else if (!root)
			(void)usleep(100000);
	}
	(void)close(s);
	if (!gone && waitpid(pid, &st, 0) != pid)
		return (0);
	return ((root || geteuid() == 0) && WIFEXITED(st) &&
	    WEXITSTATUS(st) ==
	    INSTALL_EXIT_UNWRITTEN && logged(log, "fetch release failed"));
}

/* How many fetched releases the run's TMPDIR holds (update-boot's). */
static int
fetched_left(void)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if ((d = opendir(dir)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, ".swmrel", 7) == 0)
			n++;
	(void)closedir(d);
	return (n);
}

/* Open img the dom0 way with key and mount it at dir/<name>. */
static int
dom0_mount(const char *img, const uint8_t key[KEYS_DATA_KEY_LEN],
    const char *name, struct dmcrypt *dc, char *mnt, size_t cap)
{
	char	node[512];
	int	fd;

	(void)snprintf(node, sizeof(node), "%s/%s.node", dir, name);
	(void)snprintf(mnt, cap, "%s/%s.mnt", dir, name);
	if ((mkdir(mnt, 0700) != 0 && errno != EEXIST) ||
	    (fd = open(img, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return (-1);
	if (dmcrypt_open(fd, key, KEYS_DATA_KEY_LEN,
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, dc) != 0)
		return (-1);
	if (mount(dc->node, mnt, "xfs", 0, NULL) != 0) {
		(void)dmcrypt_close(dc);
		return (-1);
	}
	return (0);
}

static void
dom0_umount(const char *mnt, struct dmcrypt *dc)
{
	(void)umount(mnt);
	(void)dmcrypt_close(dc);
}

/* The loop devices this run attached, freed at exit if still attached. */
#define LOOPS_MAX	8
static char	loops[LOOPS_MAX][64];

/*
 * A sparse file of DISK_BYTES on a loop with partitions and logical
 * sectors of ss bytes (4096: a 4Kn disk); its path.
 */
/*
 * The file img on a loop device of sector size ss, its partitions read,
 * the device's name into dev and into loops[] for the cleanup.  0, or
 * -1.
 */
static int
loop_on(const char *img, unsigned ss, char *dev, size_t cap)
{
	char	cmd[1200];
	FILE	*f;
	size_t	i;

	(void)snprintf(cmd, sizeof(cmd), "losetup -fP -b %u --show '%s'", ss,
	    img);
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	if (fgets(dev, (int)cap, f) == NULL) {
		(void)pclose(f);
		return (-1);
	}
	(void)pclose(f);
	dev[strcspn(dev, "\n")] = '\0';
	for (i = 0; i < LOOPS_MAX; i++)
		if (loops[i][0] == '\0') {
			(void)snprintf(loops[i], sizeof(loops[i]), "%s", dev);
			break;
		}
	return (0);
}

static int
loop_disk(const char *name, unsigned ss, char *dev, size_t cap)
{
	char	img[512];

	at(name, img, sizeof(img));
	if (close(open(img, O_WRONLY | O_CREAT | O_EXCL, 0600)) != 0 ||
	    truncate(img, (off_t)DISK_BYTES) != 0 ||
	    loop_on(img, ss, dev, cap) != 0)
		return (-1);
	/* The loop holds it: its blocks go with loop_free, not at exit. */
	(void)unlink(img);
	return (0);
}

static void
loop_free(const char *dev)
{
	char	cmd[sizeof(loops[0]) + sizeof("losetup -d ''")];
	size_t	i;

	(void)snprintf(cmd, sizeof(cmd), "losetup -d '%.*s'",
	    (int)sizeof(loops[0]) - 1, dev);
	(void)system(cmd);
	for (i = 0; i < LOOPS_MAX; i++)
		if (strcmp(loops[i], dev) == 0)
			loops[i][0] = '\0';
}

/* At exit, however it comes: the loops this run left, and its dir. */
static void
cleanup(void)
{
	char	cmd[600];
	size_t	i;

	for (i = 0; i < LOOPS_MAX; i++)
		if (loops[i][0] != '\0')
			loop_free(loops[i]);
	(void)snprintf(cmd, sizeof(cmd), "rm -rf --one-file-system '%s'", dir);
	(void)system(cmd);
}

/*
 * The watchdog fired: exit, so cleanup runs (a death by the signal itself
 * would skip it and leave the loops and the dir).
 */
static void
watchdog(int sig)
{
	(void)sig;
	(void)write(STDOUT_FILENO, "\n  FAIL: the watchdog fired\n", 29);
	exit(1);
}

/* The size of the block device at path into *bytes; 0, or -1. */
static int
part_bytes(const char *path, uint64_t *bytes)
{
	int	fd, rc;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = ioctl(fd, BLKGETSIZE64, bytes) == 0 ? 0 : -1;
	(void)close(fd);
	return (rc);
}

/* Is the 64 KiB of path at off zeros (or unreadable)? */
static int
zeros_at(const char *path, off_t off)
{
	uint8_t	buf[65536];
	size_t	i;
	int	fd, z = 1;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (1);
	if (pread(fd, buf, sizeof(buf), off) == (ssize_t)sizeof(buf))
		for (i = 0; z && i < sizeof(buf); i++)
			z = buf[i] == 0;
	(void)close(fd);
	return (z);
}

/* Where the old install's mark lies: past the new ESP, in swmdata. */
#define OLD_MARK	(1400 * MIB)
/* Where a mark lies inside the new ESP, past what mkfs.vfat writes. */
#define ESP_MARK	(512 * MIB)
/* Where partition 2 starts (the ESP at its floor), and a mark inside it. */
#define P2_AT		((1 + APPLIANCE_ESP_MIN_MIB) * MIB)
#define SWAP_MARK	(256 * MIB)

/*
 * An old install on a new loop disk dir/<name>: a GPT whose partition 1
 * is p1_mib from 1 MiB (0: no table at all), a mark at off; then an
 * install with no swap over it (--force when it has a table), its fill
 * failing -- the disk laid out, swmdata made, the first image begun.
 * *kept: is the mark still there?  0 when the install ran and failed at
 * the fill, as it must; -1.
 */
static int
old_install(const char *name, unsigned ss, unsigned long long p1_mib,
    off_t off, const char *log, int *kept)
{
	uint8_t	mark[4096], back[4096];
	char	dev[64], cmd[512];
	size_t	i;
	int	fd, rc = -1;

	for (i = 0; i < sizeof(mark); i++)
		mark[i] = (uint8_t)"OLDKEYS!"[i % 8];
	if (loop_disk(name, ss, dev, sizeof(dev)) != 0)
		return (-1);
	(void)snprintf(cmd, sizeof(cmd), "printf 'label: gpt\\nstart=1MiB, "
	    "size=%lluMiB, type=uefi\\n' | sfdisk -q '%s' >/dev/null 2>&1 && "
	    "udevadm settle", p1_mib, dev);
	if ((p1_mib != 0 && system(cmd) != 0) ||
	    (fd = open(dev, O_RDWR | O_CLOEXEC)) < 0)
		goto out;
	if (pwrite(fd, mark, sizeof(mark), off) != (ssize_t)sizeof(mark) ||
	    fsync(fd) != 0) {
		(void)close(fd);
		goto out;
	}
	(void)close(fd);
	answer_at("old.conf", "us", dev, "UTC", REPO,
	    "allow_hotplug = yes\nswap = none\n");
	if (install("old.conf", "pw", "rel", "fill-bad", log, p1_mib != 0) !=
	    1 || !logged(log, "fill (image 0) failed") ||
	    (fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		goto out;
	if (pread(fd, back, sizeof(back), off) == (ssize_t)sizeof(back)) {
		*kept = memcmp(mark, back, sizeof(mark)) == 0;
		rc = 0;
	}
	(void)close(fd);
out:
	loop_free(dev);
	return (rc);
}

/* This run's loop devices now (dev_ours), or -1. */
static int
count_loops(void)
{
	return (count_ours("loop", NULL));
}

/* This run's device-mapper devices now (dev_ours), or -1. */
static int
count_maps(void)
{
	return (count_ours("dm-", NULL));
}

/* Is anything mounted at a path holding s? */
static int
mounted_under(const char *s)
{
	char	 line[1024];
	FILE	*f;
	int	 found = 0;

	if ((f = fopen("/proc/self/mounts", "r")) == NULL)
		return (1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, s) != NULL)
			found = 1;
	(void)fclose(f);
	return (found);
}

/* dir/<name> copied whole, times too, to dir/<name>.was, its path in was. */
static void
esp_keep(const char *name, char *was, size_t cap)
{
	char	e[512], cmd[1200];

	at(name, e, sizeof(e));
	(void)snprintf(was, cap, "%s.was", e);
	(void)snprintf(cmd, sizeof(cmd), "cp -a '%s' '%s'", e, was);
	if (system(cmd) != 0)
		errx(1, "%s", cmd);
}

/* Does dir/<name> hold, bytes alone, what was holds, but skip (or NULL)? */
static int
esp_kept(const char *name, const char *was, const char *skip)
{
	char	e[512], cmd[1400];

	at(name, e, sizeof(e));
	(void)snprintf(cmd, sizeof(cmd), "diff -r -q %s%s '%s' '%s' "
	    ">/dev/null", skip != NULL ? "-x " : "", skip != NULL ? skip : "",
	    was, e);
	return (system(cmd) == 0);
}

/*
 * A password changed (upgrade_passwd) on an ESP the provisioner laid:
 * marco's slot opens with the new one alone, to the same master;
 * marcob's slot as it was; every other ESP file its bytes; the ESP one
 * time; no name said.  Then each refusal leaves the ESP as it was.  A
 * keys.wrap not written: before its rename the old password opens it,
 * after it the new one does, each said; each way the ESP one time.
 */
static void
passwd_legs(struct built *b)
{
	struct chpw	cw;
	uint8_t		m0[KEYS_MASTER_LEN], m1[KEYS_MASTER_LEN], *keep;
	struct timespec	t;
	char		buf[4096], e[512], was[600], p[600];
	size_t		klen;
	pid_t		pid;
	int		ok, hold, st;

	TEST("passwd: new password opens the world, the old no more");
	if (esp_at("pw1", UP_VERSION, UP_DATE, 0, "") != 0)
		errx(1, "esp_at pw1");
	at("pw1", e, sizeof(e));
	esp_keep("pw1", was, sizeof(was));
	memset(&cw, 0, sizeof(cw));
	cw.esp = "pw1";
	cw.user = users[0];
	cw.old = passes[0];
	cw.new = "a-new-one-42";
	memset(&t, 0, sizeof(t));
	ok = unwrap(e, users[0], passes[0], m0) == 0 &&
	    caught(chpw_run, &cw, buf, sizeof(buf)) == 0 && cw.wiped &&
	    strstr(buf, "marco") == NULL &&
	    unwrap(e, users[0], "a-new-one-42", m1) == 0 &&
	    memcmp(m0, m1, sizeof(m0)) == 0 &&
	    unwrap(e, users[0], passes[0], m1) != 0 &&
	    unwrap(e, users[1], passes[1], m1) == 0 &&
	    memcmp(m0, m1, sizeof(m0)) == 0 && !has_new("pw1") &&
	    one_mtime(e, &t, 0) && t.tv_sec == UP_STAMP &&
	    esp_kept("pw1", was, PROVISION_WRAP_NAME);
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("passwd refused: a wrong password now, no name said");
	cw.old = "wrong-one";
	cw.new = "another-one-7";
	if (chpw_refused(&cw, "no world opens with that username and "
	    "password", buf, sizeof(buf)))
		PASS();
	else
		FAILM("taken");
	TEST("passwd refused: an empty new password");
	cw.old = "a-new-one-42";
	cw.new = "";
	if (chpw_refused(&cw, "new password: 1-", buf,
	    sizeof(buf)))
		PASS();
	else
		FAILM("taken");
	TEST("passwd refused: a new password the stub cannot type");
	cw.new = "caf\xc3\xa9-cafe";
	if (chpw_refused(&cw, "new password: 1-", buf,
	    sizeof(buf)))
		PASS();
	else
		FAILM("taken");
	TEST("passwd refused: another update holds the ESP");
	cw.new = "another-one-7";
	hold = esp_held("pw1");
	ok = hold >= 0 && chpw_refused(&cw, "another update", buf,
	    sizeof(buf));
	if (hold >= 0)
		(void)close(hold);
	if (ok)
		PASS();
	else
		FAILM("taken");
	TEST("passwd refused: an ESP time not whole, even seconds");
	cw.stamp = UP_STAMP + 1;
	if (chpw_refused(&cw, "time is not whole even seconds", buf,
	    sizeof(buf)))
		PASS();
	else
		FAILM("taken");
	cw.stamp = 0;

	/*
	 * The keys' pages cannot be pinned, in a child: RLIMIT_MEMLOCK 0,
	 * and as root no capability past it.  Refused before keys.wrap is
	 * read.
	 */
	TEST("passwd refused: a master that cannot be locked in memory");
	(void)fflush(stdout);
	if ((pid = fork()) == 0) {
		struct rlimit	rl = { 0, 0 };

		_exit(session_caps_drop_phase2(0) == 0 &&
		    setrlimit(RLIMIT_MEMLOCK, &rl) == 0 &&
		    chpw_refused(&cw, "mlock world's master", buf,
		    sizeof(buf)) ? 0 : 1);
	}
	if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0)
		PASS();
	else
		FAILM("taken, or refused for another reason");

	TEST("passwd refused: no keys.wrap, then one that does not parse");
	if (esp_at("pw4", UP_VERSION, UP_DATE, 0, "") != 0)
		errx(1, "esp_at pw4");
	cw.esp = "pw4";
	cw.old = passes[0];
	at("pw4/" PROVISION_WRAP_NAME, p, sizeof(p));
	ok = (keep = slurp(p, &klen)) != NULL && unlink(p) == 0 &&
	    chpw_refused(&cw, PROVISION_WRAP_NAME ": No such file", buf,
	    sizeof(buf));
	if (keep != NULL) {
		memset(keep, 0, klen);
		put(p, keep, klen, 0600);
		free(keep);
	}
	ok = ok && chpw_refused(&cw, PROVISION_WRAP_NAME ": not a "
	    PROVISION_WRAP_NAME, buf, sizeof(buf));
	if (ok)
		PASS();
	else
		FAILM("taken");

	/*
	 * A temp keys.wrap that cannot be removed, a directory so named:
	 * nothing written, before the rename; the old password still
	 * opens it, said; the ESP one time, written or not.
	 */
	TEST("passwd: keys.wrap not written: the old password opens it");
	if (esp_at("pw2", UP_VERSION, UP_DATE, 0, "") != 0)
		errx(1, "esp_at pw2");
	at("pw2", e, sizeof(e));
	at("pw2/" PROVISION_WRAP_NAME PROVISION_NEW_SUFFIX, p, sizeof(p));
	if (mkdir(p, 0755) != 0)
		err(1, "%s", p);
	esp_keep("pw2", was, sizeof(was));
	cw.esp = "pw2";
	memset(&t, 0, sizeof(t));
	ok = unwrap(e, users[0], passes[0], m0) == 0 &&
	    caught(chpw_run, &cw, buf, sizeof(buf)) != 0 && cw.wiped &&
	    strstr(buf, "remove stale blob") != NULL &&
	    strstr(buf, "keys.wrap is not written; old password still "
	    "opens it") != NULL && strstr(buf, "marco") == NULL &&
	    unwrap(e, users[0], passes[0], m1) == 0 &&
	    memcmp(m0, m1, sizeof(m0)) == 0 &&
	    unwrap(e, users[0], "another-one-7", m1) != 0 &&
	    esp_kept("pw2", was, NULL) && one_mtime(e, &t, 0) &&
	    t.tv_sec == UP_STAMP;
	if (ok)
		PASS();
	else
		FAILM(buf);

	/*
	 * The ESP's directory not synced, in a child (a seccomp filter): a
	 * failure past the rename.  The new password opens it, said; every
	 * other file its bytes; the ESP one time.
	 */
	TEST("passwd: keys.wrap renamed, not synced: the new one may open");
	if (esp_at("pw3", UP_VERSION, UP_DATE, 0, "") != 0)
		errx(1, "esp_at pw3");
	at("pw3", e, sizeof(e));
	esp_keep("pw3", was, sizeof(was));
	if (unwrap(e, users[0], passes[0], m0) != 0)
		errx(1, "unwrap pw3");
	cw.esp = "pw3";
	memset(&t, 0, sizeof(t));
	ok = chpw_denied(&cw, __NR_fsync, "keys.wrap may hold new wrap: "
	    "try new password, then password now") &&
	    unwrap(e, users[0], "another-one-7", m1) == 0 &&
	    memcmp(m0, m1, sizeof(m0)) == 0 &&
	    unwrap(e, users[0], passes[0], m1) != 0 && !has_new("pw3") &&
	    esp_kept("pw3", was, PROVISION_WRAP_NAME) &&
	    one_mtime(e, &t, 0) && t.tv_sec == UP_STAMP;
	if (ok)
		PASS();
	else
		FAILM("not refused so, or not the new wrap");

	/*
	 * The rename itself fails, in a child: the temp file written, then
	 * removed.  The old password opens keys.wrap, said; every file its
	 * bytes, no temp left; the ESP one time.
	 */
	TEST("passwd: keys.wrap not renamed: the old password opens it");
	if (esp_at("pw5", UP_VERSION, UP_DATE, 0, "") != 0)
		errx(1, "esp_at pw5");
	at("pw5", e, sizeof(e));
	esp_keep("pw5", was, sizeof(was));
	if (unwrap(e, users[0], passes[0], m0) != 0)
		errx(1, "unwrap pw5");
	cw.esp = "pw5";
	memset(&t, 0, sizeof(t));
	ok = chpw_denied(&cw, RENAME_NR, "keys.wrap is not written; old "
	    "password still opens it") &&
	    unwrap(e, users[0], passes[0], m1) == 0 &&
	    memcmp(m0, m1, sizeof(m0)) == 0 &&
	    unwrap(e, users[0], "another-one-7", m1) != 0 &&
	    !has_new("pw5") && esp_kept("pw5", was, NULL) &&
	    one_mtime(e, &t, 0) && t.tv_sec == UP_STAMP;
	explicit_bzero(m0, sizeof(m0));
	explicit_bzero(m1, sizeof(m1));
	if (ok)
		PASS();
	else
		FAILM("not refused so, or a temp file left");
}

/*
 * swmtool passwd on the install's ESP (espdev, mounted by the command at
 * efi, read here at mnt): a second line of another username refused, and
 * an empty new password before any advice on it; marco's slot under a new
 * password, then back; marcob's untouched; the ESP unmounted after each.
 */
static void
passwd_on_install(char *espdev, const char *efi, const char *mnt)
{
	char		pf[600], lines[160], *pv[8];
	uint8_t		m[KEYS_MASTER_LEN];
	int		ok, rc;

	TEST("swmtool passwd on the install's ESP, and back");
	at("pwch", pf, sizeof(pf));
	pv[0] = swmtool;
	pv[1] = w_passwd;
	pv[2] = w_passwords;
	pv[3] = pf;
	pv[4] = w_esp;
	pv[5] = espdev;
	pv[6] = NULL;
	(void)setenv("SWM_EFI", efi, 1);
	/* Line 2 another username: refused, first. */
	(void)snprintf(lines, sizeof(lines), "%s %s\n%s a-new-one-42\n",
	    users[0], passes[0], users[1]);
	puts_to(pf, lines, 0600);
	rc = run_log("lpw0", NULL, NULL, pv);
	ok = rc != 0 && logged("lpw0", "line 2: not same username");
	/* An empty new password: refused before the advice to take it. */
	(void)snprintf(lines, sizeof(lines), "%s %s\n%s \n", users[0],
	    passes[0], users[0]);
	puts_to(pf, lines, 0600);
	rc = run_log("lpw1", NULL, NULL, pv);
	ok = ok && rc != 0 && logged("lpw1", "new password: 1-") &&
	    !logged_quiet("lpw1", "Weak password");
	(void)snprintf(lines, sizeof(lines), "%s %s\n%s a-new-one-42\n",
	    users[0], passes[0], users[0]);
	puts_to(pf, lines, 0600);
	rc = run_log("lpw", NULL, NULL, pv);
	ok = ok && rc == 0 &&
	    logged("lpw", "passwd: new password opens") &&
	    !mounted_under(dir) &&
	    mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0 &&
	    unwrap(mnt, users[0], "a-new-one-42", m) == 0 &&
	    unwrap(mnt, users[0], passes[0], m) != 0 &&
	    unwrap(mnt, users[1], passes[1], m) == 0;
	(void)umount(mnt);
	(void)snprintf(lines, sizeof(lines), "%s a-new-one-42\n%s %s\n",
	    users[0], users[0], passes[0]);
	puts_to(pf, lines, 0600);
	rc = run_log("lpw2", NULL, NULL, pv);
	(void)unsetenv("SWM_EFI");
	ok = ok && rc == 0 && mount(espdev, mnt, "vfat", MS_RDONLY, NULL) ==
	    0 && unwrap(mnt, users[0], passes[0], m) == 0;
	(void)umount(mnt);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(lines, sizeof(lines));
	if (ok)
		PASS();
	else
		FAILM("not changed, not back, or not unmounted");
}

/* dev's bytes, whole, hashed (FNV-1a 64); 0 if it cannot be read. */
static uint64_t
dev_hash(const char *dev)
{
	static uint8_t	 buf[1 << 20];
	uint64_t	 h = 0xcbf29ce484222325ULL;
	ssize_t		 r, i;
	int		 fd;

	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	while ((r = read(fd, buf, sizeof(buf))) > 0)
		for (i = 0; i < r; i++)
			h = (h ^ buf[i]) * 0x100000001b3ULL;
	(void)close(fd);
	return (r == 0 ? h : 0);
}

/* Is every image in store at the store's one time (session_store_stamp)? */
static int
store_one_time(const char *store)
{
	struct stat	 sd, st;
	struct dirent	*de;
	DIR		*d;
	char		 p[700];
	int		 ok = 1;

	if (stat(store, &sd) != 0 || (d = opendir(store)) == NULL)
		return (0);
	while (ok && (de = readdir(d)) != NULL) {
		(void)snprintf(p, sizeof(p), "%s/%s", store, de->d_name);
		if (de->d_name[0] == '.' || lstat(p, &st) != 0 ||
		    !S_ISREG(st.st_mode))
			continue;
		ok = st.st_mtim.tv_sec == sd.st_mtim.tv_sec &&
		    st.st_mtim.tv_nsec == sd.st_mtim.tv_nsec &&
		    st.st_atim.tv_sec == sd.st_mtim.tv_sec &&
		    st.st_atim.tv_nsec == sd.st_mtim.tv_nsec;
		if (!ok)
			printf("\n    %s: not the store's time", de->d_name);
	}
	(void)closedir(d);
	return (ok);
}

/* label's root, opened under master at m (dc): 0, or -1. */
static int
root_open(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, struct dmcrypt *dc, char *m, size_t cap)
{
	uint8_t	key[KEYS_DATA_KEY_LEN];
	char	img[600];
	int	rc;

	(void)snprintf(img, sizeof(img), "%s/images/%s", smnt, label);
	rc = keys_data_key(master, label, key) == 0 && dom0_mount(img, key,
	    "rootw", dc, m, cap) == 0 ? 0 : -1;
	explicit_bzero(key, sizeof(key));
	return (rc);
}

/* s, a file at rel in label's root, its directories made.  0, or -1. */
static int
root_plant(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, const char *rel, const char *s)
{
	struct dmcrypt	 dc;
	char		 m[256], p[600], *c;
	int		 rc;

	if (root_open(smnt, master, label, &dc, m, sizeof(m)) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", m, rel);
	for (c = p + strlen(m) + 1, rc = 0; rc == 0 &&
	    (c = strchr(c, '/')) != NULL; c++) {
		*c = '\0';
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			rc = -1;
		*c = '/';
	}
	if (rc == 0)
		puts_to(p, s, 0755);
	dom0_umount(m, &dc);
	return (rc);
}

/* Is rel in label's root, anything, never followed?  1 or 0. */
static int
root_has(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, const char *rel)
{
	struct dmcrypt	 dc;
	struct stat	 sb;
	char		 m[256], p[600];
	int		 has;

	if (root_open(smnt, master, label, &dc, m, sizeof(m)) != 0)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/%s", m, rel);
	has = lstat(p, &sb) == 0;
	dom0_umount(m, &dc);
	return (has);
}

/*
 * The root image label in the store at smnt opened with key, its file
 * rel read into out (NUL-ended, cap); 1 if it is there.
 */
static int
root_holds(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, const char *rel, char *out, size_t cap)
{
	struct dmcrypt	 dc;
	uint8_t		 key[KEYS_DATA_KEY_LEN], *b;
	char		 img[600], m[256], p[600];
	size_t		 n;
	int		 ok = 0;

	(void)snprintf(img, sizeof(img), "%s/images/%s", smnt, label);
	if (keys_data_key(master, label, key) != 0 ||
	    dom0_mount(img, key, "addroot", &dc, m, sizeof(m)) != 0) {
		explicit_bzero(key, sizeof(key));
		return (0);
	}
	explicit_bzero(key, sizeof(key));
	(void)snprintf(p, sizeof(p), "%s/%s", m, rel);
	if ((b = slurp(p, &n)) != NULL && n < cap) {
		memcpy(out, b, n + 1);
		ok = 1;
	}
	free(b);
	dom0_umount(m, &dc);
	return (ok);
}

/*
 * marco's config on the ESP espdev, mounted at m for the call: its
 * session_image line renamed and sealed anew, the blob's bytes before
 * into *was (malloc'd); or, *was given, those bytes put back.  0, or -1.
 */
static int
config_noroot(const char *espdev, const char *m,
    const uint8_t master[KEYS_MASTER_LEN], uint8_t **was, size_t *wlen)
{
	struct keys_config	 c;
	char			 name[KEYS_BLOB_NAME_LEN + 1], p[700], *s;
	uint8_t			 pt[KEYS_CONFIG_MAX], out[KEYS_CONFIG_MAX];
	uint8_t			 conf[KEYS_CONFIG_CONF_MAX + 1], *env = NULL;
	size_t			 envlen, n;
	ssize_t			 len;
	int			 dfd = -1, rc = -1;

	if (mount(espdev, m, "vfat", 0, NULL) != 0)
		return (-1);
	if (keys_blob_name(master, KEYS_BLOB_CONFIG, users[0], name) != 0 ||
	    (dfd = open(m, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		goto out;
	if (*was != NULL) {
		rc = provision_replace_at(dfd, name, *was, *wlen, NULL);
		goto out;
	}
	(void)snprintf(p, sizeof(p), "%s/%s", m, name);
	if ((*was = slurp(p, wlen)) == NULL || (len = open_blob(m, master,
	    KEYS_BLOB_CONFIG, users[0], pt, sizeof(pt))) <= 0 ||
	    keys_config_parse(pt, (size_t)len, &c) != 0 ||
	    c.len[KEYS_CONFIG_CONF] >= sizeof(conf))
		goto out;
	memcpy(conf, c.f[KEYS_CONFIG_CONF], c.len[KEYS_CONFIG_CONF]);
	conf[c.len[KEYS_CONFIG_CONF]] = '\0';
	if ((s = strstr((char *)conf, "session_image[")) == NULL)
		goto out;
	s[12] = 'x';
	c.f[KEYS_CONFIG_CONF] = conf;
	if ((n = keys_config_build(&c, out, sizeof(out))) != 0 &&
	    (env = provision_seal(master, KEYS_BLOB_CONFIG, users[0], out, n,
	    name, &envlen)) != NULL)
		rc = provision_replace_at(dfd, name, env, envlen, NULL);
out:
	free(env);
	explicit_bzero(pt, sizeof(pt));
	if (dfd >= 0)
		(void)close(dfd);
	if (umount(m) != 0)
		rc = -1;
	return (rc);
}

/*
 * What update leaves in a root's /added (the stand-in's words): xbps
 * first, then every package, from the worlds' repo bound in, and by
 * --repo too (UPDATED_R).
 */
#define MIRROR_R	"-R /.swmrepo -R https://mirror.lan/current " \
			"-R https://mirror.lan/current/nonfree"

/*
 * update's second line is every package, the repos alone; its third is
 * -Sy, the session essentials after the repos (answer_essentials, the
 * list fill uses): built here from the same list, so a tool that joins
 * it changes no test.  repos is each line's repos, "-R /.swmrepo" or
 * MIRROR_R; before, what the root's /added held already (add's lines),
 * or "".
 */
static const char *
updated(const char *before, const char *repos)
{
	static char	buf[2048];
	size_t		n, i;

	n = (size_t)snprintf(buf, sizeof(buf), "%s%s xbps\n%s\n-Sy %s", before,
	    repos, repos, repos);
	for (i = 0; answer_essentials[i] != NULL && n < sizeof(buf); i++)
		n += (size_t)snprintf(buf + n, sizeof(buf) - n, " %s",
		    answer_essentials[i]);
	if (n < sizeof(buf))
		n += (size_t)snprintf(buf + n, sizeof(buf) - n, "\n");
	if (n >= sizeof(buf))
		errx(1, "updated: the essentials overflow the line");
	return (buf);
}
#define UPDATED		updated("", "-R /.swmrepo")
#define UPDATED_R	updated("", MIRROR_R)

/* Where the stand-in xbps-install lies in a root (SWM_XBPS, the hook). */
#define ADD_STANDIN	"/usr/bin/swm-xbps"

/*
 * The stand-in (xbps_standin, beside this test) in the root label of the
 * store at smnt, at ADD_STANDIN, with the /etc, /dev and /proc every
 * root has.  0, or -1.
 */
static int
root_standin(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label)
{
	static const char *const	dirs[] = { "etc", "dev", "proc", "usr",
	    "usr/bin" };
	struct dmcrypt			dc;
	uint8_t				key[KEYS_DATA_KEY_LEN];
	char				img[600], m[256], p[600], s[600];
	size_t				i;
	int				rc;

	(void)snprintf(img, sizeof(img), "%s/images/%s", smnt, label);
	rc = keys_data_key(master, label, key) == 0 && dom0_mount(img, key,
	    "standin", &dc, m, sizeof(m)) == 0 ? 0 : -1;
	explicit_bzero(key, sizeof(key));
	if (rc != 0)
		return (-1);
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", m, dirs[i]);
		if (mkdir(p, 0755) != 0 && errno != EEXIST)
			rc = -1;
	}
	(void)snprintf(p, sizeof(p), "%s" ADD_STANDIN, m);
	(void)snprintf(s, sizeof(s), "%s/xbps_standin", bindir);
	(void)unlink(p);
	if (rc != 0 || copy_file(s, AT_FDCWD, p, 0755) != 0 ||
	    chmod(p, 0755) != 0)
		rc = -1;
	dom0_umount(m, &dc);
	return (rc);
}

/*
 * The root label's /etc a link to to, the real one kept aside; or, to
 * NULL, the real one put back.  0, or -1.
 */
static int
root_etc(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *label, const char *to)
{
	struct dmcrypt	 dc;
	uint8_t		 key[KEYS_DATA_KEY_LEN];
	char		 img[600], m[256], e[600], k[600];
	int		 rc;

	(void)snprintf(img, sizeof(img), "%s/images/%s", smnt, label);
	rc = keys_data_key(master, label, key) == 0 && dom0_mount(img, key,
	    "etc", &dc, m, sizeof(m)) == 0 ? 0 : -1;
	explicit_bzero(key, sizeof(key));
	if (rc != 0)
		return (-1);
	(void)snprintf(e, sizeof(e), "%s/etc", m);
	(void)snprintf(k, sizeof(k), "%s/etc.kept", m);
	if (to != NULL)
		rc = rename(e, k) == 0 && symlink(to, e) == 0 ? 0 : -1;
	else
		rc = unlink(e) == 0 && rename(k, e) == 0 ? 0 : -1;
	dom0_umount(m, &dc);
	return (rc);
}

/* pid's parent, from /proc/<pid>/stat; or 0. */
static pid_t
ppid_of(pid_t pid)
{
	char	 p[64], b[512], *s;
	ssize_t	 n;
	long	 pp = 0;
	int	 fd;

	(void)snprintf(p, sizeof(p), "/proc/%ld/stat", (long)pid);
	if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
		return (0);
	n = read(fd, b, sizeof(b) - 1);
	(void)close(fd);
	if (n <= 0)
		return (0);
	b[n] = '\0';
	if ((s = strrchr(b, ')')) == NULL || sscanf(s + 1, " %*c %ld",
	    &pp) != 1)
		return (0);
	return ((pid_t)pp);
}

/*
 * The stand-in running under top, by its command line, waited for; or 0.
 * Another run's may run beside it.
 */
static pid_t
standin_pid(pid_t top)
{
	struct dirent	*de;
	DIR		*d;
	char		 p[300], c[64];
	ssize_t		 n;
	pid_t		 pid = 0, up;
	int		 k, fd, i;

	for (k = 0; pid == 0 && k < 100; k++) {
		if ((d = opendir("/proc")) == NULL)
			return (0);
		while (pid == 0 && (de = readdir(d)) != NULL) {
			if (de->d_name[0] < '0' || de->d_name[0] > '9')
				continue;
			(void)snprintf(p, sizeof(p), "/proc/%s/cmdline",
			    de->d_name);
			if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
				continue;
			n = read(fd, c, sizeof(c) - 1);
			(void)close(fd);
			if (n <= 0 || (c[n] = '\0', strcmp(c, ADD_STANDIN) != 0))
				continue;
			up = (pid_t)atol(de->d_name);
			for (i = 0; i < 16 && up > 1 && up != top; i++)
				up = ppid_of(up);
			if (up == top)
				pid = (pid_t)atol(de->d_name);
		}
		(void)closedir(d);
		if (pid == 0)
			(void)usleep(100000);
	}
	return (pid);
}

/*
 * swmtool open or close of user (open with password pass, --rw when rw)
 * on the ESP espdev, its output to dir/<log>; its exit status.
 */
static int
open_run(const char *log, const char *espdev, const char *pf,
    const char *verb, const char *user, const char *pass, int rw)
{
	char	 line[128], *av[10];
	int	 n = 0;

	(void)snprintf(line, sizeof(line), "%s %s\n", user, pass);
	puts_to(pf, line, 0600);
	av[n++] = swmtool;
	av[n++] = (char *)verb;
	if (rw)
		av[n++] = w_rw;
	if (strcmp(verb, "open") == 0) {
		av[n++] = w_esp;
		av[n++] = (char *)espdev;
		av[n++] = w_passwords;
		av[n++] = (char *)pf;
	}
	av[n++] = (char *)user;
	av[n] = NULL;
	return (run_log(log, NULL, NULL, av));
}

/* The swmtool open and close legs, by bit; each set is a leg that failed. */
#define OPEN_LEGS	12
static const char *const	open_leg[OPEN_LEGS] = {
	"swmtool open: read-only, the root's mark, the home; no write",
	"swmtool open refused: open twice; add refused while open",
	"swmtool close: unmounted, unmapped, the store one time",
	"swmtool open --rw: a write lands in the image",
	"swmtool close refused: a world not open",
	"swmtool open refused: a wrong password, a root in use",
	"swmtool open: a VM world, its one image at root; points --session of "
	"its VM: its disk's, none yet",
	"swmtool close: a node not open's removed alone, its mapping kept",
	"swmtool points, open --point: the hour's point, read-only, closed; "
	"points --back: the home rolled back, the anchor first, undone; "
	"points --root: the root's listed, rolled back, undone; a VM's refused",
	"swmtool place: none; made on a disk, shown; again refused; adopted; "
	"a copy under another key refused; open beside an open; a VM "
	"session's under its disk's own key",
	"swmtool open --esp: a name alone is under /dev; one not there refused",
	"swmtool place phrase: the master's 12 words on a terminal, "
	"numbered, the time in the world's record; off one, or a wrong "
	"password, refused, no word said, the time not moved",
};

/*
 * swmtool open --point h, or points --back h (opt w_point or w_back), or
 * swmtool points (opt NULL), of user, its credential (user, pass) written
 * to pf first, as open_run's; its output to dir/<log>; its exit status.
 */
static int
point_run(const char *log, const char *espdev, const char *pf, char *opt,
    const char *h, const char *user, const char *pass, int rw)
{
	char	 line[128], *av[12];
	int	 n = 0;

	/* Its own credential, as open_run's: a close before wrote none. */
	(void)snprintf(line, sizeof(line), "%s %s\n", user, pass);
	puts_to(pf, line, 0600);
	av[n++] = swmtool;
	av[n++] = opt == w_point ? w_open : w_points;
	if (rw)
		av[n++] = w_rw;
	if (opt != NULL) {
		av[n++] = opt;
		av[n++] = (char *)h;
	}
	av[n++] = w_esp;
	av[n++] = (char *)espdev;
	av[n++] = w_passwords;
	av[n++] = (char *)pf;
	av[n++] = (char *)user;
	av[n] = NULL;
	return (run_log(log, NULL, NULL, av));
}

/*
 * A flat point of marco's home, the old layout: the image copied into
 * the store under this hour's flat name; then a file into the home, so
 * the point holds the home before it.  swmtool points moves it into its
 * session's directory first, the flat name gone, its hour's there, and
 * lists it as 1, its time local and no UTC hour; open --point 1 mounts
 * the point read-only at /mnt/marco/point without the file, the home
 * with it, and a write to the point is refused; close takes it down with
 * the rest.  A number past the list opens nothing and says so; a word,
 * or an hour, not a number is refused.  The point removed after.  0, or
 * -1.
 */
/*
 * The file open as in copied to a new file to beneath dfd: by
 * copy_file_range, or read and written where that is refused across
 * two kinds of file system (EXDEV).  0, or -1.
 */
static int
file_copy_fd(int in, int dfd, const char *to)
{
	static uint8_t	b[1 << 20];
	struct stat	sb;
	off_t		left;
	ssize_t		n, w;
	int		out, ok, rw = 0;

	out = openat(dfd, to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ok = out >= 0 && fstat(in, &sb) == 0 && lseek(in, 0, SEEK_SET) == 0;
	for (left = ok ? sb.st_size : 0; ok && left > 0; left -= n) {
		if (!rw && (n = copy_file_range(in, NULL, out, NULL,
		    (size_t)left, 0)) > 0)
			continue;
		if (!rw && errno != EXDEV)
			ok = 0;
		rw = 1;
		if (ok && (n = read(in, b, left < (off_t)sizeof(b) ?
		    (size_t)left : sizeof(b))) <= 0)
			ok = 0;
		for (w = 0; ok && w < n; w += (ssize_t)sb.st_blksize)
			ok = write(out, b + w, (size_t)(n - w) <
			    (size_t)sb.st_blksize ? (size_t)(n - w) :
			    (size_t)sb.st_blksize) > 0;
	}
	if (out >= 0)
		ok = close(out) == 0 && ok;
	return (ok ? 0 : -1);
}

/* from copied to a new file to, both beneath dfd.  0, or -1. */
static int
file_copy(int dfd, const char *from, const char *to)
{
	int	in, rc;

	if ((in = openat(dfd, from, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	rc = file_copy_fd(in, dfd, to);
	(void)close(in);
	return (rc);
}

/* A file's bytes summed (FNV-1a): the same bytes, the same sum. */
static int
file_sum(int dfd, const char *name, uint64_t *sum)
{
	static uint8_t	b[1 << 20];
	uint64_t	h = 1469598103934665603ULL;
	ssize_t		n, i;
	int		fd;

	if ((fd = openat(dfd, name, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	while ((n = read(fd, b, sizeof(b))) > 0)
		for (i = 0; i < n; i++) {
			h ^= b[i];
			h *= 1099511628211ULL;
		}
	(void)close(fd);
	*sum = h;
	return (n < 0 ? -1 : 0);
}

/*
 * Session ab's directory in the store's tt/, as swmtool makes it
 * (keys_tt_dir under the world's master), into out as tt/<it>/<h>: hex,
 * no session's name in the store.  0, or -1.
 */
static int
point_path_of(const uint8_t master[KEYS_MASTER_LEN], const char *name,
    const char *h, char *out, size_t len)
{
	char	d[KEYS_TT_DIR_LEN + 1];

	if (keys_tt_dir(master, name, d) != 0 || snprintf(out, len,
	    "%s/%s/%s", POINTS_STORE_DIR, d, h) >= (int)len)
		return (-1);
	return (0);
}

/* Session ab's point h's path in the store. */
static int
point_path(const uint8_t master[KEYS_MASTER_LEN], const char *h, char *out,
    size_t len)
{
	return (point_path_of(master, "ab", h, out, len));
}

static int
point_legs(const char *espdev, const char *store, const char *pf,
    const uint8_t master[KEYS_MASTER_LEN], const char *home, int maps)
{
	struct stat	sb;
	char		h[POINTS_HOUR_LEN + 1], pn[KEYS_POINT_NAME_LEN + 1];
	char		ho[POINTS_HOUR_LEN + 1];
	char		pp[PATH_MAX] = "", po[PATH_MAX] = "";
	int		in = -1, fd, ok;

	ok = points_hour(time(NULL), h) == 0 && points_hour(time(NULL) -
	    3600, ho) == 0 && keys_point_name(master, home, h, pn) == 0 &&
	    (in = openat(AT_FDCWD, store, O_RDONLY | O_DIRECTORY)) >= 0 &&
	    file_copy(in, home, pn) == 0;
	ok = ok && open_run("lp0", espdev, pf, "open", users[0], passes[0],
	    1) == 0 && (fd = open("/mnt/marco/home/after-point", O_WRONLY |
	    O_CREAT | O_CLOEXEC, 0644)) >= 0 && close(fd) == 0 &&
	    open_run("lp1", espdev, pf, "close", users[0], "", 0) == 0;
	/* An old layout's flat point: moved into its session's directory. */
	ok = ok && point_run("lp2", espdev, pf, NULL, NULL, users[0],
	    passes[0], 0) == 0 && logged("lp2", "   1  ") &&
	    logged("lp2", "(0 h ago)") &&
	    !logged("lp2", h) && faccessat(in, pn, F_OK, 0) != 0 &&
	    point_path(master, h, pp, sizeof(pp)) == 0 &&
	    faccessat(in, pp, F_OK, 0) == 0;
	ok = ok && point_run("lp3", espdev, pf, w_point, "1", users[0],
	    passes[0], 0) == 0 &&
	    logged("lp3", "point of") &&
	    stat("/mnt/marco/point", &sb) == 0 &&
	    stat("/mnt/marco/home/after-point", &sb) == 0 &&
	    stat("/mnt/marco/point/after-point", &sb) != 0 &&
	    open("/mnt/marco/point/x", O_WRONLY | O_CREAT | O_CLOEXEC,
	    0644) < 0 && errno == EROFS &&
	    open_run("lp4", espdev, pf, "close", users[0], "", 0) == 0 &&
	    stat("/mnt/marco", &sb) != 0 && count_maps() == maps;
	ok = ok && point_run("lp5", espdev, pf, w_point, "2", users[0],
	    passes[0], 0) == 1 &&
	    logged("lp5", "no point 2: swmtool points lists 1") &&
	    stat("/mnt/marco", &sb) != 0 && count_maps() == maps;
	ok = ok && point_run("lp6", espdev, pf, w_point, "today", users[0],
	    passes[0], 0) == 2 && logged("lp6", "not number") &&
	    point_run("lp7",
	    espdev, pf, w_point, h, users[0], passes[0], 0) == 2 &&
	    logged("lp7", "not number");
	/*
	 * points --back (the rollback), with point 2 the hour before's, the
	 * home without the file as point 1 is.  A fault between the anchor
	 * and the home leaves the anchor gone, the home as it was; --back 2
	 * then puts point 2 in place of the home, the home without the file,
	 * the home as it was this hour's point, point 1, with it; a number
	 * past the list refused; --back 1 trades point 1 and the home, the
	 * home with the file again.  Run in one hour, as lp2's "(0 h ago)".
	 */
	if (ok) {
		char	an[PATH_MAX];

		ok = point_path(master, POINTS_ANCHOR, an, sizeof(an)) == 0 &&
		    point_path(master, ho, po, sizeof(po)) == 0 &&
		    file_copy(in, pp, po) == 0 &&
		    (fd = openat(in, an, O_WRONLY | O_CREAT | O_EXCL |
		    O_CLOEXEC, 0600)) >= 0 && close(fd) == 0;
		(void)setenv("SWM_FAULT", "home-mid", 1);
		ok = ok && point_run("lr0", espdev, pf, w_back, "2", users[0],
		    passes[0], 0) == 1 && logged("lr0", "stopped between "
		    "anchor and home") && faccessat(in, an, F_OK, 0) != 0;
		(void)unsetenv("SWM_FAULT");
		ok = ok && open_run("lr1", espdev, pf, "open", users[0],
		    passes[0], 0) == 0 &&
		    stat("/mnt/marco/home/after-point", &sb) == 0 &&
		    open_run("lr2", espdev, pf, "close", users[0], "", 0) == 0;
		ok = ok && point_run("lr3", espdev, pf, w_back, "2", users[0],
		    passes[0], 0) == 0 &&
		    logged("lr3", "home is point 2's") &&
		    open_run("lr4", espdev, pf, "open", users[0], passes[0],
		    0) == 0 && stat("/mnt/marco/home/after-point", &sb) != 0 &&
		    open_run("lr5", espdev, pf, "close", users[0], "", 0) == 0;
		ok = ok && point_run("lr6", espdev, pf, w_point, "1", users[0],
		    passes[0], 0) == 0 &&
		    stat("/mnt/marco/point/after-point", &sb) == 0 &&
		    open_run("lr7", espdev, pf, "close", users[0], "", 0) == 0;
		ok = ok && point_run("lr8", espdev, pf, w_back, "9", users[0],
		    passes[0], 0) == 1 && logged("lr8", "no point 9");
		ok = ok && point_run("lr9", espdev, pf, w_back, "1", users[0],
		    passes[0], 0) == 0 && open_run("lr10", espdev, pf, "open",
		    users[0], passes[0], 0) == 0 &&
		    stat("/mnt/marco/home/after-point", &sb) == 0 &&
		    open_run("lr11", espdev, pf, "close", users[0], "",
		    0) == 0 &&
		    count_maps() == maps;
		if (!ok)
			printf("    points --back: no\n");
	}
	/*
	 * A point whose log was never replayed: a file written in the
	 * home, the file system shut down hard (the file in its log
	 * alone), the image made the hour's point.  Rescue's open --point
	 * replays the log on a clone of its own: the file there, the
	 * point's bytes as they were.  Read norecovery, the file was not.
	 */
	if (ok && in >= 0) {
		uint64_t	s0 = 0, s1 = 0;

		(void)unlinkat(in, pp, 0);
		ok = open_run("lpd0", espdev, pf, "open", users[0], passes[0],
		    1) == 0 && (fd = open("/mnt/marco/home/in-the-log",
		    O_WRONLY | O_CREAT | O_CLOEXEC, 0644)) >= 0 &&
		    write(fd, "log", 3) == 3 && fsync(fd) == 0 &&
		    close(fd) == 0 &&
		    run_log("lpd1", NULL, NULL, (char *[]){
		    (char *)"/usr/bin/env", (char *)"xfs_io",
		    (char *)"-x", (char *)"-c", (char *)"shutdown -f",
		    (char *)"/mnt/marco/home", NULL }) == 0 &&
		    open_run("lpd2", espdev, pf, "close", users[0], "", 0) == 0;
		ok = ok && file_copy(in, home, pp) == 0;
		ok = ok && file_sum(in, pp, &s0) == 0 &&
		    point_run("lpd3", espdev, pf, w_point, "1", users[0],
		    passes[0], 0) == 0 &&
		    stat("/mnt/marco/point/in-the-log", &sb) == 0 &&
		    open_run("lpd4", espdev, pf, "close", users[0], "", 0) ==
		    0 && store_one_time(store) &&
		    file_sum(in, pp, &s1) == 0 && s0 == s1 &&
		    count_maps() == maps;
		if (!ok)
			printf("    a point's log replayed on a clone: no\n");
	}
	if (in >= 0) {
		(void)unlinkat(in, pn, 0);
		if (pp[0] != '\0')
			(void)unlinkat(in, pp, 0);
		if (po[0] != '\0')
			(void)unlinkat(in, po, 0);
		(void)close(in);
	}
	return (ok ? 0 : -1);
}

/*
 * swmtool place init and show, the
 * ttvm booted from this tree (--tree) on an XFS image standing
 * for a USB disk, a backups directory on it: the session has none;
 * init makes it there and show says where; init again is refused, the
 * session has one; with its record gone from the session's directory (a
 * reinstall), init adopts the place's header, its copies kept; place
 * open beside an open of the world reaches the place, the open kept.  The
 * place is a file, so not the boot disk.  No /dev/kvm, or a tree with
 * no swm-vmm or kernels: said, passed over.  0, or -1.
 */
/*
 * The place image img on a loop, mounted at mnt (made): its directory's
 * fd, *on whether it is mounted, dev the loop; -1 said.  place_off undoes
 * whatever it did.
 */
static int
place_on(const char *img, const char *mnt, char *dev, size_t devlen, int *on)
{
	int	dfd;

	*on = 0;
	dev[0] = '\0';
	if (loop_on(img, 512, dev, devlen) != 0) {
		printf("    the place on a loop: no\n");
		return (-1);
	}
	if (mkdir(mnt, 0700) != 0 || !(*on = mount(dev, mnt, "xfs", 0,
	    NULL) == 0) || (dfd = open(mnt, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) < 0) {
		printf("    the place %s at %s: %s\n", dev, mnt,
		    strerror(errno));
		return (-1);
	}
	return (dfd);
}

static void
place_off(const char *mnt, const char *dev, int on, int dfd)
{
	if (dfd >= 0)
		(void)close(dfd);
	if (on)
		(void)umount(mnt);
	(void)rmdir(mnt);
	if (dev[0] != '\0')
		loop_free(dev);
}

/* Session sess's header on the place at dfd opened with pass.  0, or -1. */
static int
place_hdr(int dfd, const char *sess, const char *pass, struct keys_place *p)
{
	static uint8_t	hdr[KEYS_PLACE_HDR_LEN];
	char		f[128];
	int		fd, ok;

	(void)snprintf(f, sizeof(f), "backups/%s/h0", sess);
	if ((fd = openat(dfd, f, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	ok = read(fd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) &&
	    keys_place_open(hdr, sizeof(hdr), pass, NULL, p) == 0;
	(void)close(fd);
	return (ok ? 0 : -1);
}

/*
 * A copy on the place image img whose data is under a home key of its
 * own, as a place adopted before its key was compared may
 * hold: an XFS under a random key, the LUKS magic before it, as a home
 * is; its manifest the place's own, sealed under the key the place's
 * header h0 opens to with pass, for the copy's name at hour.  Written
 * into backups/<sess> with the place on a loop device.  0, or -1.
 */
#define FOREIGN_SIZE	(320LL << 20)	/* mkfs.xfs: 300 MiB at least */
static int
foreign_copy(const char *img, const char *sess, const char *pass,
    const char *hour)
{
	struct keys_place	 p;
	struct dmcrypt		 dc;
	struct runs		 ru;
	uint8_t			 key[KEYS_HOME_KEY_LEN], *sealed = NULL;
	char			 dev[64], mnt[600], f[600], node[64];
	char			 name[KEYS_COPY_NAME_LEN + 1];
	size_t			 slen;
	int			 fd = -1, hfd = -1, ofd, dfd = -1, ok = 0;
	int			 on = 0;

	at("foreign.img", f, sizeof(f));
	at("foreign.mnt", mnt, sizeof(mnt));
	(void)snprintf(node, sizeof(node), "/dev/appl-foreign-%d",
	    (int)getpid());
	/* The image under its own key: LUKS magic, XFS past the offset. */
	if (keys_random(key, sizeof(key)) != 0 || (fd = open(f, O_RDWR |
	    O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0 || ftruncate(fd,
	    FOREIGN_SIZE) != 0 || pwrite(fd, "LUKS\xba\xbe", 6, 0) != 6 ||
	    fsync(fd) != 0 || dmcrypt_open(fd, key, sizeof(key),
	    DMCRYPT_LUKS2_OFFSET_SECTORS, node, NULL, &dc) != 0) {
		printf("    foreign: the image\n");
		return (-1);
	}
	fd = -1;
	ok = run_log("lpf-mkfs", NULL, NULL, (char *[]){ (char *)"/usr/bin/env",
	    (char *)"mkfs.xfs", (char *)"-q", (char *)"-f", node, NULL }) == 0;
	(void)dmcrypt_close(&dc);
	(void)unlink(node);
	explicit_bzero(key, sizeof(key));
	if (!ok)
		printf("    foreign: mkfs.xfs on the image (lpf-mkfs)\n");
	/* The place on a loop: its header's keys, the copy, its manifest. */
	if (ok && (hfd = open(f, O_RDONLY | O_CLOEXEC)) < 0) {
		printf("    foreign: the image again: %s\n", strerror(errno));
		ok = 0;
	}
	ok = ok && (dfd = place_on(img, mnt, dev, sizeof(dev), &on)) >= 0;
	if (ok && (place_hdr(dfd, sess, pass, &p) != 0 ||
	    keys_copy_name(p.names, hour, name) != 0)) {
		printf("    foreign: the place's header\n");
		ok = 0;
	}
	ok = ok && place_manifest_of(hfd, FOREIGN_SIZE, hour, name,
	    p.manifest, &ru, &sealed, &slen) == 0;
	if (ok) {
		(void)snprintf(f, sizeof(f), "backups/%s/%s", sess, name);
		if ((ok = file_copy_fd(hfd, dfd, f) == 0) == 0)
			printf("    foreign: the copy %s: %s\n", f,
			    strerror(errno));
	}
	if (ok) {
		(void)snprintf(f, sizeof(f), "backups/%s/%s.m", sess, name);
		ok = (ofd = openat(dfd, f, O_WRONLY | O_CREAT | O_EXCL |
		    O_CLOEXEC, 0600)) >= 0 && write(ofd, sealed, slen) ==
		    (ssize_t)slen && close(ofd) == 0;
		if (!ok)
			printf("    foreign: the manifest %s: %s\n", f,
			    strerror(errno));
	}
	explicit_bzero(&p, sizeof(p));
	free(sealed);
	place_off(mnt, dev, on, dfd);
	if (hfd >= 0)
		(void)close(hfd);
	at("foreign.img", f, sizeof(f));
	(void)unlink(f);
	return (ok ? 0 : -1);
}

/*
 * A root's points, in its label's directory, "root:" and the label: a
 * point of the hour before, the root as it is; a file written into the
 * root after (open --rw); points --root lists the one point; --back 1 the
 * root without the file, the root with it this hour's point, 1 in the
 * list; --back 1 again the file back.  A VM session's --root refused: its
 * root is its disk.  0, or -1.
 */
static int
root_point_legs(const char *espdev, const char *store, const char *pf,
    const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    const char *root)
{
	char		 rn[128], ho[POINTS_HOUR_LEN + 1], pp[PATH_MAX];
	char		 cred[128];
	char		*av[10];
	int		 in = -1, fd, ok, n = 0;

	(void)snprintf(rn, sizeof(rn), "root:%s", root);
	pp[0] = '\0';
	ok = points_hour(time(NULL) - 3600, ho) == 0;
	ok = ok && point_path_of(master, rn, "", pp, sizeof(pp)) == 0;
	ok = ok && (in = openat(AT_FDCWD, store, O_RDONLY | O_DIRECTORY)) >= 0;
	ok = ok && (mkdirat(in, pp, 0700) == 0 || errno == EEXIST);
	ok = ok && point_path_of(master, rn, ho, pp, sizeof(pp)) == 0;
	ok = ok && file_copy(in, root, pp) == 0;
	if (!ok)
		printf("    lrt: the root's point not made: %s (%s)\n", pp,
		    strerror(errno));
	ok = ok && open_run("lrt0", espdev, pf, "open", users[0], passes[0],
	    1) == 0 && (fd = open("/mnt/marco/root/after-root-point",
	    O_WRONLY | O_CREAT | O_CLOEXEC, 0644)) >= 0 && close(fd) == 0 &&
	    open_run("lrt1", espdev, pf, "close", users[0], "", 0) == 0;
	(void)snprintf(cred, sizeof(cred), "%s %s\n", users[0], passes[0]);
	puts_to(pf, cred, 0600);
	av[n++] = swmtool;
	av[n++] = w_points;
	av[n++] = (char *)"--root";
	av[n++] = w_esp;
	av[n++] = (char *)espdev;
	av[n++] = w_passwords;
	av[n++] = (char *)pf;
	av[n++] = (char *)users[0];
	av[n] = NULL;
	if (!ok)
		printf("    lrt: the file not written into the root\n");
	ok = ok && run_log("lrt2", NULL, NULL, av) == 0 &&
	    logged("lrt2", "   1  ");
	/* --back 1: the root without the file; again: the file back. */
	{
		char	*ab[] = { swmtool, w_points, (char *)"--root", w_back,
		    (char *)"1", w_esp, (char *)espdev, w_passwords,
		    (char *)pf, (char *)users[0], NULL };

		puts_to(pf, cred, 0600);
		ok = ok && run_log("lrt3", NULL, NULL, ab) == 0 &&
		    !root_has(smnt, master, root, "after-root-point");
		if (!ok)
			(void)logged("lrt3", "\x01");
		puts_to(pf, cred, 0600);
		ok = ok && run_log("lrt4", NULL, NULL, ab) == 0 &&
		    root_has(smnt, master, root, "after-root-point");
	}
	/* A VM session's root is its disk: refused. */
	(void)snprintf(cred, sizeof(cred), "%s %s\n", users[3], passes[3]);
	puts_to(pf, cred, 0600);
	{
		char	*av2[] = { swmtool, w_points, (char *)"--root",
		    (char *)"--session", (char *)"orchid", w_esp,
		    (char *)espdev, w_passwords, (char *)pf,
		    (char *)users[3], NULL };

		ok = ok && run_log("lrt5", NULL, NULL, av2) == 1 &&
		    logged("lrt5", "VM session's root is disk");
	}
	(void)snprintf(cred, sizeof(cred), "%s %s\n", users[0], passes[0]);
	puts_to(pf, cred, 0600);
	if (in >= 0)
		(void)close(in);
	return (ok ? 0 : -1);
}

/*
 * swmtool place phrase: marco's world's recovery phrase on a terminal,
 * each word numbered as keys_phrase_words writes the master's, and the
 * time it was shown in the world's record in the store, the store at its
 * one time; off a terminal, refused with no word said (stdout a log,
 * stdin no terminal either: the phrase goes to a terminal alone); a
 * wrong password refused and no word said; neither moves the time.  No
 * VM.
 */
static int	script_run(const char *, const char *, const char *,
		    char *const []);

static int
phrase_legs(const char *espdev, const char *pf, const char *store,
    const uint8_t master[KEYS_MASTER_LEN])
{
	static char		got[4096];
	struct e2e_tty		e;
	struct keys_place_rec	r;
	uint8_t			key[KEYS_PHRASE_KEY_LEN];
	char			w[KEYS_PHRASE_MAX], want[32], first[16];
	char			line[160], name[KEYS_BLOB_NAME_LEN + 1];
	char			*p, *sp, *av[9];
	time_t			t0 = time(NULL);
	int			i = 0, ok, sfd = -1;

	memset(&r, 0, sizeof(r));
	keys_phrase_key(master, key);
	keys_phrase_words(key, w);
	explicit_bzero(key, sizeof(key));
	(void)snprintf(first, sizeof(first), "%.*s", (int)strcspn(w, " "), w);
	av[0] = swmtool;
	av[1] = (char *)"place";
	av[2] = (char *)"phrase";
	av[3] = w_esp;
	av[4] = (char *)espdev;
	av[5] = w_passwords;
	av[6] = (char *)pf;
	av[7] = (char *)users[0];
	av[8] = NULL;
	(void)snprintf(line, sizeof(line), "%s %s\n", users[0], passes[0]);
	puts_to(pf, line, 0600);
	/* On a terminal: its stdout a pty's slave. */
	memset(&e, 0, sizeof(e));
	e.argv = av;
	e.envp = environ;
	e.tty = E2E_TTY_OUT;
	e.ms = TTY_WAIT_MS;
	e.outfd = -1;
	e.out = got;
	e.outcap = sizeof(got);
	ok = e2e_tty_run(&e) == 0;
	for (p = strtok_r(w, " ", &sp); ok && p != NULL;
	    p = strtok_r(NULL, " ", &sp)) {
		(void)snprintf(want, sizeof(want), "%3d %-9s", ++i, p);
		ok = strstr(got, want) != NULL;
	}
	/* The store first: reading the record moves its access time. */
	if (ok && i == KEYS_PHRASE_WORDS && !store_one_time(store)) {
		printf("\n    lph: the store not at its one time\n");
		ok = 0;
	}
	ok = ok && i == KEYS_PHRASE_WORDS &&
	    (sfd = open(store, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0;
	ok = ok && keys_blob_name(master, KEYS_BLOB_PLACE, NULL, name) == 0 &&
	    place_rec_load(sfd, name, master, &r) >= 0;
	if (ok && (r.phrase < t0 || r.phrase > time(NULL))) {
		printf("\n    lph: the time kept %lld, not of the run\n",
		    (long long)r.phrase);
		ok = 0;
	}
	/* A time no run would write: a run that wrongly does is seen. */
	r.phrase = 1;
	ok = ok && place_rec_store(sfd, name, master, &r) == 0 &&
	    session_store_stamp(sfd) == 0;
	ok = ok && script_run("lph0", "", NULL, av) == 1 &&
	    logged("lph0", "shown on terminal alone") &&
	    !logged_quiet("lph0", first);
	(void)snprintf(line, sizeof(line), "%s %s\n", users[0], "wrong");
	puts_to(pf, line, 0600);
	ok = ok && script_run("lph1", "", NULL, av) == 1 &&
	    logged("lph1", "wrong username or password") &&
	    !logged_quiet("lph1", first) &&
	    place_rec_load(sfd, name, master, &r) >= 0 && r.phrase == 1;
	if (sfd >= 0)
		(void)close(sfd);
	explicit_bzero(&r, sizeof(r));
	explicit_bzero(w, sizeof(w));
	explicit_bzero(got, sizeof(got));
	return (ok ? 0 : -1);
}

/* The end of ttvm's console a failed place leg prints. */
#define PLACE_VM_TAIL	4096

static int
place_legs(const char *espdev, const char *pf, const char *store,
    const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t dmaster[KEYS_MASTER_LEN], const char *dlabel)
{
	char	img[600], proto[600], vlog[600], rec[PATH_MAX];
	char	*mk[] = { (char *)"/usr/bin/env", (char *)"mkfs.xfs",
	    (char *)"-q", (char *)"-m", (char *)"reflink=1", (char *)"-p",
	    proto, img, NULL };
	char	*av[16];
	int	fd, sfd = -1, ok;

	if (access("/dev/kvm", R_OK | W_OK) != 0)
		return (1);
	if ((access(REGRESS_DIR "/../build/vmm/swm-vmm", X_OK) != 0 &&
	    access(REGRESS_DIR "/../bin/swm-vmm", X_OK) != 0) ||
	    access(REGRESS_DIR "/../build/kernel", F_OK) != 0) {
		printf("\n    no ttvm in this tree: make check-backup-vm "
		    "builds its parts\n");
		return (1);
	}
	/* marco's credential: a close before wrote none. */
	(void)snprintf(img, sizeof(img), "%s %s\n", users[0], passes[0]);
	puts_to(pf, img, 0600);
	at("place.img", img, sizeof(img));
	at("place.proto", proto, sizeof(proto));
	at("place.vm", vlog, sizeof(vlog));
	puts_to(proto, "/\n0 0\nd--755 0 0\nbackups d--755 0 0\n$\n$\n",
	    0644);
	if ((fd = open(img, O_CREAT | O_TRUNC | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, 512LL << 20) != 0 || close(fd) != 0 ||
	    run_log("lpm", NULL, NULL, mk) != 0)
		return (-1);
	av[0] = swmtool;
	av[1] = (char *)"place";
	av[2] = (char *)"show";
	av[3] = (char *)"--tree";
	av[4] = (char *)REGRESS_DIR "/..";
	av[5] = (char *)"--vmlog";
	av[6] = vlog;
	av[7] = w_esp;
	av[8] = (char *)espdev;
	av[9] = w_passwords;
	av[10] = (char *)pf;
	av[11] = (char *)users[0];
	av[12] = NULL;
	ok = run_log("lp10", NULL, NULL, av) == 0 &&
	    logged("lp10", "no place");
	av[2] = (char *)"init";
	av[12] = img;
	av[13] = (char *)"backups";
	av[14] = NULL;
	/* The first to boot ttvm: why it did not, swmtool's. */
	if (ok && run_log("lp11", NULL, NULL, av) != 0) {
		show_log("lp11");
		ok = 0;
	}
	ok = ok && logged("lp11", "place: made at usb:") &&
	    logged("lp11", "run swmtool place phrase there");
	av[2] = (char *)"show";
	av[12] = NULL;
	ok = ok && run_log("lp12", NULL, NULL, av) == 0 &&
	    logged("lp12", "usb:") && logged("lp12", "/backups");
	av[2] = (char *)"init";
	av[12] = img;
	ok = ok && run_log("lp13", NULL, NULL, av) == 1 &&
	    logged("lp13", "session has place");
	/* A reinstall: the record gone, the place's header there. */
	ok = ok && (sfd = open(store, O_RDONLY | O_DIRECTORY |
	    O_CLOEXEC)) >= 0 && point_path(master, "record", rec,
	    sizeof(rec)) == 0 && unlinkat(sfd, rec, 0) == 0 &&
	    run_log("lp14", NULL, NULL, av) == 0 &&
	    logged("lp14", "adopted, copies kept");
	/*
	 * A VM session's place: its header holds the disk's own key
	 * (keys_data_key of its label under the world's master, as the
	 * monitor maps it), never the world's home key.  The decoy's
	 * orchid, a VM session, on the same place image.
	 */
	{
		struct keys_place	 q;
		uint8_t			 want[KEYS_DATA_KEY_LEN];
		char			 dev[64], mnt[600];
		int			 on, dfd;
		char	 cred[128];
		char	*vv[] = { swmtool, (char *)"place", (char *)"init",
		    (char *)"--tree", (char *)REGRESS_DIR "/..",
		    (char *)"--vmlog", vlog, w_esp, (char *)espdev,
		    w_passwords, (char *)pf, (char *)"--session",
		    (char *)"orchid", (char *)users[3], img,
		    (char *)"backups", NULL };

		(void)snprintf(cred, sizeof(cred), "%s %s\n", users[3],
		    passes[3]);
		puts_to(pf, cred, 0600);
		if (ok && (run_log("lpv", NULL, NULL, vv) != 0 ||
		    !logged("lpv", "place: made at usb:") ||
		    logged_quiet("lpv", "key does not open"))) {
			(void)logged("lpv", "\x01");	/* its output said */
			ok = 0;
		}
		at("place.mnt", mnt, sizeof(mnt));
		dev[0] = '\0';
		on = 0;
		dfd = ok ? place_on(img, mnt, dev, sizeof(dev), &on) : -1;
		if (ok && (dfd < 0 || place_hdr(dfd, "orchid", passes[3],
		    &q) != 0 || keys_data_key(dmaster, dlabel, want) != 0 ||
		    memcmp(q.home, want, sizeof(want)) != 0)) {
			printf("    lpv: the header's key is not the disk's\n");
			ok = 0;
		}
		if (dev[0] != '\0')
			place_off(mnt, dev, on, dfd);
		explicit_bzero(&q, sizeof(q));
		explicit_bzero(want, sizeof(want));
		(void)snprintf(cred, sizeof(cred), "%s %s\n", users[0],
		    passes[0]);
		puts_to(pf, cred, 0600);
	}
	/*
	 * place restore, on the world's own place: past its record, to the
	 * copy, of which there is none: refused, the record kept.  A copy
	 * really taken back is test_travel's.  A copy there whose data is
	 * under another home key (foreign_copy): its manifest holds, it does
	 * not open as a home under the place's key, refused, the home as it
	 * was, with the file written before.
	 */
	{
		struct stat	 sb;
		char		 cred[128];
		char		*ar[] = { swmtool, (char *)"place",
		    (char *)"restore", (char *)"--tree",
		    (char *)REGRESS_DIR "/..", (char *)"--vmlog", vlog, w_esp,
		    (char *)espdev, w_passwords, (char *)pf,
		    (char *)"--session", (char *)"ab",
		    (char *)"20261025T09Z", img, (char *)"backups",
		    (char *)users[0], NULL };
		char		*af[] = { swmtool, (char *)"place",
		    (char *)"restore", (char *)"--tree",
		    (char *)REGRESS_DIR "/..", (char *)"--vmlog", vlog, w_esp,
		    (char *)espdev, w_passwords, (char *)pf,
		    (char *)"20261025T08Z", img,
		    (char *)"backups", (char *)users[0], NULL };

		ok = ok && run_log("lp1r", NULL, NULL, ar) == 1 &&
		    logged("lp1r", "no copy of") &&
		    run_log("lp1s", NULL, NULL, av) == 1 &&
		    logged("lp1s", "session has place");
		ok = ok && open_run("lpf0", espdev, pf, "open", users[0],
		    passes[0], 1) == 0 && (fd = open("/mnt/marco/home/"
		    "before-restore", O_WRONLY | O_CREAT | O_CLOEXEC, 0644)) >=
		    0 && close(fd) == 0 && open_run("lpf1", espdev, pf, "close",
		    users[0], "", 0) == 0;
		/*
		 * The place is the world's own session's, backups/ab (lp11);
		 * the copy's hour is not 09Z, which the legs after find no
		 * copy of.
		 */
		if (ok && foreign_copy(img, "ab", passes[0],
		    "20261025T08Z") != 0) {
			printf("    a foreign copy: not written\n");
			ok = 0;
		}
		/* Its credential again: the close before wrote none. */
		(void)snprintf(cred, sizeof(cred), "%s %s\n", users[0],
		    passes[0]);
		puts_to(pf, cred, 0600);
		if (ok && (fd = run_log("lpf2", NULL, NULL, af)) != 1) {
			printf("    a foreign copy's restore: exit %d, not 1 "
			    "(lpf2)\n", fd);
			(void)log_holds("lpf2", "does not open as home", 1);
			ok = 0;
		}
		ok = ok && logged("lpf2", "does not open as home") &&
		    open_run("lpf3", espdev, pf, "open", users[0], passes[0],
		    0) == 0 && stat("/mnt/marco/home/before-restore", &sb) ==
		    0 && open_run("lpf4", espdev, pf, "close", users[0], "",
		    0) == 0;
		if (!ok)
			printf("    a foreign copy's restore: no\n");
	}
	/*
	 * place open beside an open of the world (rescue's dead-box story):
	 * past /mnt/marco to the place, which has no copy yet, the world's
	 * open kept; close takes it all.  The session's directory is
	 * backups/ab, --session's; with none, backups/marco, the world's
	 * name's, is not there, and that is said.
	 */
	{
		struct stat	 sb;
		char		*ao[] = { swmtool, (char *)"place",
		    (char *)"open", (char *)"--tree", (char *)REGRESS_DIR "/..",
		    (char *)"--vmlog", vlog, w_passwords, (char *)pf,
		    (char *)"--store", (char *)store, (char *)"--session",
		    (char *)"ab", (char *)"20261025T09Z", img,
		    (char *)"backups", (char *)users[0], NULL };
		char		*an[] = { swmtool, (char *)"place",
		    (char *)"open", (char *)"--tree", (char *)REGRESS_DIR "/..",
		    (char *)"--vmlog", vlog, w_passwords, (char *)pf,
		    (char *)"--store", (char *)store, (char *)"20261025T09Z",
		    img, (char *)"backups", (char *)users[0], NULL };

		ok = ok && open_run("lp15", espdev, pf, "open", users[0],
		    passes[0], 0) == 0 &&
		    run_log("lp16", NULL, NULL, ao) == 1 &&
		    logged("lp16", "no copy of 20261025T09Z") &&
		    run_log("lp18", NULL, NULL, an) == 1 &&
		    logged("lp18", "no directory backups/marco") &&
		    stat("/mnt/marco/root/mark", &sb) == 0 &&
		    stat("/mnt/marco/place", &sb) != 0 &&
		    open_run("lp17", espdev, pf, "close", users[0], "",
		    0) == 0 && stat("/mnt/marco", &sb) != 0;
	}
	/* ttvm's console, every boot's (--vmlog), its end. */
	if (!ok)
		show_tail("place.vm", PLACE_VM_TAIL);
	(void)unlink(img);
	(void)unlink(proto);
	if (sfd >= 0)
		(void)close(sfd);
	return (ok ? 0 : -1);
}

/*
 * The open legs, in a child in a mount namespace of its own with a tmpfs
 * on /mnt (what they open never reaches this host's): the store at
 * store under swmdata at smnt, the ESP espdev (SWM_EFI and SWM_STORE
 * set), marco's home image home.  The failed legs' bits; the legs this
 * host cannot run (no /dev/kvm: the place), open_skip's.  OPEN_LEGS bits
 * are more than an exit status holds: both go back over a pipe.
 */
static int	open_skip;

static int
open_legs(const char *espdev, const char *smnt, const char *store,
    const uint8_t master[KEYS_MASTER_LEN], char roots[4][64],
    const char *home, const uint8_t dmaster[KEYS_MASTER_LEN])
{
	struct stat	sb;
	char		pf[600], got[600], img[600], line[160];
	int		bad = 0, fd, rc, maps = count_maps();

	/* /mnt as rescue has it (setup_rescue): nosuid, nodes allowed. */
	if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC |
	    MS_PRIVATE, NULL) != 0 || mount("tmpfs", "/mnt", "tmpfs",
	    MS_NOSUID, "mode=0755") != 0)
		return ((1 << OPEN_LEGS) - 1);
	at("pwo", pf, sizeof(pf));
	rc = open_run("lo0", espdev, pf, "open", users[0], passes[0], 0);
	fd = open("/mnt/marco/root/x", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (rc != 0 || fd >= 0 || errno != EROFS ||
	    !logged("lo0", "world is open, read-only") ||
	    stat("/mnt/marco/root/mark", &sb) != 0 ||
	    stat("/mnt/marco/home", &sb) != 0 ||
	    sb.st_uid != APPLIANCE_SESSION_UID || logged_quiet("lo0", "slot"))
		bad |= 1 << 0;
	if (fd >= 0)
		(void)close(fd);
	if (open_run("lo1", espdev, pf, "open", users[0], passes[0], 0) !=
	    1 || !logged("lo1", "world is open already") ||
	    stat("/mnt/marco/root/mark", &sb) != 0)
		bad |= 1 << 1;
	{
		char	*av[10] = { swmtool, w_add, w_esp, (char *)espdev,
		    w_passwords, pf, (char *)users[0], (char *)"htop", NULL };

		if (run_log("lo2", NULL, NULL, av) != 1 ||
		    !logged("lo2", "root: not in store, or in use"))
			bad |= 1 << 1;
	}
	if (open_run("lo3", espdev, pf, "close", users[0], "", 0) != 0 ||
	    !logged("lo3", "world is closed") ||
	    stat("/mnt/marco", &sb) == 0 || count_maps() != maps ||
	    !store_one_time(store))
		bad |= 1 << 2;
	if (open_run("lo4", espdev, pf, "open", users[0], passes[0], 1) != 0 ||
	    !logged("lo4", "read-write") ||
	    (fd = open("/mnt/marco/root/rw-mark", O_WRONLY | O_CREAT |
	    O_CLOEXEC, 0644)) < 0 || write(fd, "rw\n", 3) != 3 ||
	    close(fd) != 0 ||
	    open_run("lo5", espdev, pf, "close", users[0], "", 0) != 0 ||
	    !store_one_time(store) || !root_holds(smnt, master, roots[0],
	    "rw-mark", got, sizeof(got)) || strcmp(got, "rw\n") != 0)
		bad |= 1 << 3;
	if (open_run("lo6", espdev, pf, "close", users[0], "", 0) != 1 ||
	    !logged("lo6", "that world is not open"))
		bad |= 1 << 4;
	if (open_run("lo7", espdev, pf, "open", users[1], "wrong1234", 0) !=
	    1 || !logged("lo7", "wrong username or password") ||
	    stat("/mnt/marcob", &sb) == 0)
		bad |= 1 << 5;
	(void)snprintf(img, sizeof(img), "%s/%s", store, roots[1]);
	if ((fd = open(img, O_RDONLY | O_CLOEXEC)) < 0 ||
	    flock(fd, LOCK_EX | LOCK_NB) != 0 ||
	    open_run("lo8", espdev, pf, "open", users[1], passes[1], 0) != 1 ||
	    !logged("lo8", "open: root: in use") ||
	    stat("/mnt/marcob", &sb) == 0 || count_maps() != maps)
		bad |= 1 << 5;
	if (fd >= 0)
		(void)close(fd);
	if (open_run("lo9", espdev, pf, "open", users[3], passes[3], 0) != 0 ||
	    stat("/mnt/decoy/root/mark", &sb) != 0 ||
	    stat("/mnt/decoy/home", &sb) == 0 ||
	    open_run("lo10", espdev, pf, "close", users[3], "", 0) != 0 ||
	    count_maps() != maps)
		bad |= 1 << 6;
	/*
	 * A VM session's points are its disk's, though it names no home:
	 * listed, none yet; not refused.
	 */
	(void)snprintf(line, sizeof(line), "%s %s\n", users[3], passes[3]);
	puts_to(pf, line, 0600);
	if (run_log("lo11", NULL, NULL, (char *[]){ swmtool, w_points,
	    (char *)"--session", (char *)"orchid", w_esp, (char *)espdev,
	    w_passwords, (char *)pf, (char *)users[3], NULL }) != 0 ||
	    !logged("lo11", "no points") || logged_quiet("lo11", "no home")) {
		(void)logged("lo11", "\x01");	/* its output said */
		bad |= 1 << 6;
	}
	/*
	 * A node not open's: one of swmdata's own mapping, one a plain
	 * file.  close removes the node alone; swmdata stays mapped.
	 */
	if (stat(smnt, &sb) != 0 || mkdir("/mnt/f1", 0700) != 0 ||
	    mkdir("/mnt/f1/root", 0755) != 0 || mknod("/mnt/f1/.root",
	    S_IFBLK | 0600, sb.st_dev) != 0 || mkdir("/mnt/f2", 0700) != 0 ||
	    mkdir("/mnt/f2/root", 0755) != 0 ||
	    (fd = open("/mnt/f2/.root", O_WRONLY | O_CREAT | O_CLOEXEC,
	    0600)) < 0 || close(fd) != 0 ||
	    open_run("lo11", espdev, pf, "close", "f1", "", 0) != 1 ||
	    !logged("lo11", "root's node is not open's") ||
	    open_run("lo12", espdev, pf, "close", "f2", "", 0) != 1 ||
	    !logged("lo12", "root's node is not open's") ||
	    access("/mnt/f1/.root", F_OK) == 0 ||
	    access("/mnt/f2/.root", F_OK) == 0 || count_maps() != maps ||
	    stat(store, &sb) != 0)
		bad |= 1 << 7;
	/* --esp loop0p1 is /dev/loop0p1; a name that is no device, refused. */
	if (strncmp(espdev, "/dev/", 5) != 0 ||
	    open_run("lo13", espdev + 5, pf, "open", users[3], passes[3],
	    0) != 0 || stat("/mnt/decoy/root/mark", &sb) != 0 ||
	    open_run("lo14", espdev, pf, "close", users[3], "", 0) != 0 ||
	    open_run("lo15", "nosuchesp9", pf, "open", users[3], passes[3],
	    0) != 1 || !logged("lo15",
	    "--esp /dev/nosuchesp9: no such partition") ||
	    stat("/mnt/decoy", &sb) == 0 || count_maps() != maps)
		bad |= 1 << 10;
	if (point_legs(espdev, store, pf, master, home, maps) != 0 ||
	    root_point_legs(espdev, store, pf, smnt, master, roots[0]) != 0)
		bad |= 1 << 8;
	if (phrase_legs(espdev, pf, store, master) != 0)
		bad |= 1 << 11;
	if ((rc = place_legs(espdev, pf, store, master, dmaster,
	    roots[3])) == 1)
		open_skip |= 1 << 9;
	else if (rc != 0)
		bad |= 1 << 9;
	return (bad);
}

/*
 * swmtool add on the install (the ESP espdev at efi, swmdata dev's
 * partition 3 under disk, mounted here), the stand-in xbps-install
 * (xbps_standin) laid in marco's and marcob's roots, run as the root's
 * own (SWM_XBPS, the hook), which holds its sandbox to the root alone:
 * the packages in marco's root and not in marcob's, the root unmapped,
 * the store one time, the ESP's bytes as they were; swmtool update, xbps
 * first then every package, in A's, rescue's and the decoy's (a VM's,
 * by its world's master in wm); then each refusal; open's legs, marco's
 * home image home among them.
 */
static void
add_on_install(const char *espdev, const char *efi, const char *dev,
    const uint8_t disk[KEYS_DISK_KEY_LEN],
    const uint8_t master[KEYS_MASTER_LEN], char roots[4][64],
    const char *home, uint8_t wm[3][KEYS_MASTER_LEN])
{
	struct dmcrypt		 dcs;
	struct stat		 sb;
	uint64_t		 h0;
	char			 p3[80], smnt[256], store[300], img[600];
	char			 pf[600], got[600], fake[300], p[300];
	char			 keep[320];
	char			*av[12];
	uint8_t			*was = NULL;
	size_t			 wlen = 0;
	pid_t			 pid, sp, one, mid;
	int			 fd, k, ok, rc;

	at("pwa", pf, sizeof(pf));
	(void)snprintf(p3, sizeof(p3), "%sp3", dev);
	TEST("swmtool add: the packages in A's root, which is B's");
	if (dom0_mount(p3, disk, "addswm", &dcs, smnt, sizeof(smnt)) != 0) {
		FAILM("swmdata does not open");
		return;
	}
	(void)snprintf(store, sizeof(store), "%s/images", smnt);
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_STORE", store, 1);
	(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
	av[0] = swmtool;
	av[1] = w_add;
	av[2] = w_esp;
	av[3] = (char *)espdev;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	av[8] = NULL;
	puts_to(pf, "marco banana12\n", 0600);
	ok = strcmp(roots[0], roots[1]) == 0 &&
	    root_standin(smnt, master, roots[0]) == 0;
	h0 = dev_hash(espdev);
	rc = run_log("la0", NULL, NULL, av);
	ok = ok && rc == 0 && logged("la0", "SWM_XBPS: test hook") &&
	    logged("la0", "xbps: done") &&
	    logged("la0", "htop: ok\n") &&
	    !logged_quiet("la0", "standin:") &&
	    !logged_quiet("la0", "slot") && !logged_quiet("la0", users[0]);
	/* --repo: the stand-in sees -R and the mirror. */
	av[4] = w_repo;
	av[5] = (char *)"https://mirror.lan/current";
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)users[0];
	av[9] = (char *)"htop";
	av[10] = (char *)"mpv";
	av[11] = NULL;
	rc = run_log("la1", NULL, NULL, av);
	ok = ok && rc == 0 && logged("la1", "htop: ok\nmpv: ok\n") &&
	    no_mappers() && store_one_time(store) &&
	    dev_hash(espdev) == h0 && h0 != 0;
	ok = ok && root_holds(smnt, master, roots[0], "added", got,
	    sizeof(got)) && strcmp(got, "-R /.swmrepo htop\n"
	    MIRROR_R " htop mpv\n") == 0 &&
	    !root_holds(smnt, wm[1], roots[2], "added", got, sizeof(got));
	if (ok)
		PASS();
	else
		FAILM("not added, or a time or the ESP moved");

	TEST("swmtool add refused: a wrong password, a username not there");
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	av[8] = NULL;
	puts_to(pf, "marco banana13\n", 0600);
	ok = run_log("la2", NULL, NULL, av) == 1 &&
	    logged("la2", "wrong username or password");
	puts_to(pf, "nobody banana12\n", 0600);
	av[6] = (char *)"nobody";
	ok = ok && run_log("la3", NULL, NULL, av) == 1 &&
	    logged("la3", "wrong username or password") && !logged_quiet("la3", "nobody") &&
	    dev_hash(espdev) == h0 && no_mappers();
	if (ok)
		PASS();
	else
		FAILM("taken, or the ESP moved");

	TEST("swmtool update-root: "
	    "xbps first, then every package");
	av[1] = w_update;
	av[4] = w_repo;
	av[5] = (char *)"https://mirror.lan/current";
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)users[0];
	av[9] = NULL;
	puts_to(pf, "marco banana12\n", 0600);
	rc = run_log("lu0", NULL, NULL, av);
	ok = rc == 0 &&
	    logged("lu0", "Updating VM kernels... done.\n"
	    "Updating the packages") &&
	    !logged_quiet("lu0", "xbps: done") &&
	    no_mappers() && store_one_time(store) && dev_hash(espdev) == h0 &&
	    root_holds(smnt, master, roots[0], "added", got, sizeof(got)) &&
	    strcmp(got, updated("-R /.swmrepo htop\n" MIRROR_R " htop mpv\n",
	    MIRROR_R)) == 0;
	/* A package named is add's, not update's. */
	av[9] = (char *)"htop";
	av[10] = NULL;
	ok = ok && run_log("lu1", NULL, NULL, av) == 2 &&
	    logged("lu1", "usage: swmtool update-root ") &&
	    !logged_quiet("lu1", "swmtool add");
	/*
	 * A root an empty file (place world's, no copy on the place): made
	 * anew from the release by the fill, as the install makes one, under
	 * its own label.  The fixture's fill is no root to update: the root
	 * itself put back after.
	 */
	av[9] = NULL;
	(void)snprintf(img, sizeof(img), "%s/%s", store, roots[0]);
	(void)snprintf(keep, sizeof(keep), "%s/keep.img", store);
	ok = ok && rename(img, keep) == 0 && (fd = open(img, O_WRONLY | O_CREAT |
	    O_EXCL | O_CLOEXEC, 0600)) >= 0 && close(fd) == 0;
	/* No --repo to make it from: refused, the empty file as it was. */
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = NULL;
	ok = ok && run_log("lu4", NULL, "fill", av) == 1 && logged("lu4",
	    "root is empty: give --repo to make it anew") && stat(img, &sb) ==
	    0 && sb.st_size == 0 && no_mappers();
	av[4] = w_repo;
	av[5] = (char *)"https://mirror.lan/current";
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)users[0];
	av[9] = NULL;
	ok = ok && run_log("lu3", NULL, "fill", av) != -1 &&
	    logged("lu3", "session "
	    "ab's root is empty (no copy was restored): made anew from the "
	    "release") && logged("lu3", "fill-said-this") && stat(img, &sb) ==
	    0 && sb.st_size > 0 && no_mappers();
	if (rename(keep, img) != 0)
		ok = 0;
	/* --kernels: a dir with no VM kernels refused before a password. */
	av[4] = (char *)"--kernels";
	av[5] = (char *)"/nonexistent";
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)users[0];
	av[9] = NULL;
	ok = ok && run_log("lu2", NULL, NULL, av) == 1 &&
	    logged("lu2", "/nonexistent: no VM kernels there") &&
	    no_mappers() && dev_hash(espdev) == h0;
	av[1] = w_add;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	av[8] = NULL;
	if (ok)
		PASS();
	else
		FAILM("not updated, or a time or the ESP moved");

/* What update leaves in a root's /added, by --repo. */
	TEST("swmtool update-root: "
	    "rescue's root and the decoy's (a VM's) too");
	av[1] = w_update;
	av[4] = w_repo;
	av[5] = (char *)"https://mirror.lan/current";
	av[6] = w_passwords;
	av[7] = pf;
	av[9] = NULL;
	ok = root_standin(smnt, wm[1], roots[2]) == 0 &&
	    root_standin(smnt, wm[2], roots[3]) == 0;
	/*
	 * Rescue's root as the packages leave it: its swmtool, and the
	 * worlds' repo and the VM kernels beside it, here stale (an old
	 * package): update replaces each whole with the one it laid from.
	 */
	ok = ok && root_plant(smnt, wm[1], roots[2], APPLIANCE_TOOL_DIR "/"
	    APPLIANCE_TOOL, "#!/bin/sh\n") == 0 && root_plant(smnt, wm[1],
	    roots[2], APPLIANCE_REPO_DIR "/" APPLIANCE_REPO_NAME "/old.xbps",
	    "old\n") == 0 && root_plant(smnt, wm[1], roots[2],
	    APPLIANCE_REPO_DIR "/" APPLIANCE_KERNELS_NAME "/old.zst",
	    "old\n") == 0;
	puts_to(pf, "rescue rescue12\n", 0600);
	av[8] = (char *)users[2];
	ok = ok && run_log("lu2", NULL, NULL, av) == 0 &&
	    logged("lu2", "Updating the packages... ") &&
	    !logged_quiet("lu2", "xbps: done") &&
	    !logged_quiet("lu2", "rescue repo and kernels") &&
	    !logged_quiet("lu2", "The rescue and decoy worlds") &&
	    root_holds(smnt, wm[1], roots[2], APPLIANCE_REPO_DIR "/"
	    APPLIANCE_REPO_NAME "/x86_64-repodata", got, sizeof(got)) &&
	    strcmp(got, "the test repo\n") == 0 &&
	    !root_has(smnt, wm[1], roots[2], APPLIANCE_REPO_DIR "/"
	    APPLIANCE_REPO_NAME "/old.xbps") &&
	    root_has(smnt, wm[1], roots[2], APPLIANCE_REPO_DIR "/"
	    APPLIANCE_KERNELS_NAME "/index.sig") &&
	    !root_has(smnt, wm[1], roots[2], APPLIANCE_REPO_DIR "/"
	    APPLIANCE_KERNELS_NAME "/old.zst") &&
	    !root_has(smnt, wm[1], roots[2], ".swmrepo") &&
	    root_holds(smnt, wm[1], roots[2], "added", got, sizeof(got)) &&
	    strcmp(got, UPDATED_R) == 0;
	puts_to(pf, "decoy decoy123\n", 0600);
	av[8] = (char *)users[3];
	/* The store's times before this test's own reads move them. */
	ok = ok && run_log("lu3", NULL, NULL, av) == 0 &&
	    logged("lu3", "Updating the packages... ") &&
	    !logged_quiet("lu3", "xbps: done") &&
	    !logged_quiet("lu3", "rescue repo") &&
	    no_mappers() && store_one_time(store) && dev_hash(espdev) == h0 &&
	    root_holds(smnt, wm[2], roots[3], "added", got, sizeof(got)) &&
	    strcmp(got, UPDATED_R) == 0;
	av[1] = w_add;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	av[8] = NULL;
	if (ok)
		PASS();
	else {
		show_log("lu2");
		show_log("lu3");
		FAILM("a root not updated, or a time or the ESP moved");
	}

	/* xbps's words, kept aside, said when it fails. */
	TEST("swmtool update-root: xbps fails, its words said, exit 1");
	av[1] = w_update;
	av[4] = w_repo;
	av[5] = (char *)"https://mirror.lan/current";
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)users[3];
	av[9] = NULL;
	ok = root_plant(smnt, wm[2], roots[3], "broke", "\n") == 0 &&
	    run_log("lux", NULL, NULL, av) == 1 &&
	    logged("lux", "xbps: broke\n") &&
	    logged("lux", "root: xbps-install failed") &&
	    !root_has(smnt, wm[2], roots[3], "broke") && no_mappers() &&
	    dev_hash(espdev) == h0;
	av[1] = w_add;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	av[8] = NULL;
	if (ok)
		PASS();
	else {
		show_log("lux");
		FAILM("not said, or a time or the ESP moved");
	}

	/* A store naming rescue's image by A's root's name: no key opens it. */
	TEST("swmtool add refused: a root that does not open under its key");
	puts_to(pf, "marco banana12\n", 0600);
	av[6] = (char *)users[0];
	(void)snprintf(fake, sizeof(fake), "%s/fake", smnt);
	(void)snprintf(img, sizeof(img), "%s/%s", store, roots[2]);
	(void)snprintf(got, sizeof(got), "%s/%s", fake, roots[0]);
	ok = mkdir(fake, 0700) == 0 && link(img, got) == 0;
	(void)setenv("SWM_STORE", fake, 1);
	ok = ok && run_log("la7", NULL, NULL, av) == 1 &&
	    logged("la7", "cryptsetup open failed") &&
	    !logged_quiet("la7", "mount /dev/mapper") &&
	    !logged_quiet("la7", "cryptsetup close") &&
	    !logged_quiet("la7", "xbps-install failed") && no_mappers();
	(void)setenv("SWM_STORE", store, 1);
	(void)unlink(got);
	(void)rmdir(fake);
	if (ok)
		PASS();
	else
		FAILM("taken, or a mapping left");

	TEST("swmtool add refused: the root held (another add's flock)");
	(void)snprintf(img, sizeof(img), "%s/%s", store, roots[0]);
	fd = open(img, O_RDONLY | O_CLOEXEC);
	ok = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 &&
	    run_log("la5", NULL, NULL, av) == 1 &&
	    logged("la5", "root: not in store, or in use") &&
	    !logged_quiet("la5", "xbps: done") && no_mappers();
	if (fd >= 0)
		(void)close(fd);
	if (ok)
		PASS();
	else
		FAILM("taken while held");

	/* It fails, nothing left: closed plain, the store its one time. */
	TEST("swmtool add: xbps-install fails, exit 1, closed plain");
	av[7] = (char *)"fail-now";
	rc = run_log("la9", NULL, NULL, av);
	ok = rc == 1 && logged("la9", "xbps: broke") &&
	    logged("la9", "root: xbps-install failed") &&
	    !logged_quiet("la9", "still mapped") &&
	    !logged_quiet("la9", ": ok\n") && no_mappers() &&
	    store_one_time(store) && dev_hash(espdev) == h0;
	if (ok)
		PASS();
	else
		FAILM("taken, left mapped, or detached");

	/*
	 * A process it leaves in the root ends with its pid namespace: the
	 * root is closed plain after it all the same.
	 */
	TEST("swmtool add: a process left in the root ends with it");
	av[7] = (char *)"leave-now";
	rc = run_log("la6", NULL, NULL, av);
	fd = open(img, O_RDONLY | O_CLOEXEC);
	ok = rc == 1 && logged("la6", "xbps: broke") &&
	    logged("la6", "root: xbps-install failed") &&
	    !logged_quiet("la6", "still mapped") &&
	    !logged_quiet("la6", ": ok\n") && no_mappers() &&
	    store_one_time(store) && fd >= 0 &&
	    flock(fd, LOCK_EX | LOCK_NB) == 0 && dev_hash(espdev) == h0;
	if (fd >= 0)
		(void)close(fd);
	if (ok)
		PASS();
	else
		FAILM("taken, detached, or the root left mapped");

	/*
	 * marcob's add, looked at while its xbps-install runs (reached by
	 * /proc/<pid>/root): swmtool and the two it forked hold neither the
	 * username nor the config (its hostname, nowhere else).  The mapping
	 * held open here meanwhile: the close cannot take it, and says so;
	 * let go, it goes.
	 */
	TEST("swmtool add: nothing held while xbps runs; a held root said");
	puts_to(pf, "marcob cherry12\n", 0600);
	av[6] = (char *)users[1];
	av[7] = (char *)"wait-now";
	ok = (pid = spawn_log("la10", NULL, NULL, av, 0)) > 0 &&
	    (sp = standin_pid(pid)) > 0;
	(void)snprintf(p, sizeof(p), "/proc/%ld/root/xready", ok ? (long)sp :
	    0L);
	for (k = 0; ok && k < 100 && access(p, F_OK) != 0; k++)
		(void)usleep(100000);
	one = ok ? ppid_of(sp) : 0;
	mid = one > 0 ? ppid_of(one) : 0;
	ok = ok && k < 100 && mid > 0 && ppid_of(mid) == pid &&
	    mem_holds(pid, users[1]) == 0 && mem_holds(pid, "orchard") == 0 &&
	    mem_holds(mid, users[1]) == 0 && mem_holds(mid, "orchard") == 0 &&
	    mem_holds(one, users[1]) == 0 && mem_holds(one, "orchard") == 0;
	(void)snprintf(got, sizeof(got), "/dev/mapper/swmimg-%ld-add-%.8s",
	    (long)pid, roots[1]);
	fd = open(got, O_RDONLY | O_CLOEXEC);
	if (ok) {
		(void)snprintf(p, sizeof(p), "/proc/%ld/root/xgo", (long)sp);
		puts_to(p, "", 0600);
	}
	if (pid > 0)
		ok = waitpid(pid, &rc, 0) == pid && WIFEXITED(rc) &&
		    WEXITSTATUS(rc) == 1 && ok && fd >= 0 &&
		    logged("la10", "root: still mapped; reboot rescue") &&
		    !logged_quiet("la10", ": ok\n");
	if (fd >= 0)
		(void)close(fd);
	for (k = 0; k < 50 && !no_mappers(); k++)
		(void)usleep(100000);
	ok = ok && no_mappers();
	puts_to(pf, "marco banana12\n", 0600);
	av[6] = (char *)users[0];
	av[7] = (char *)"htop";
	if (ok)
		PASS();
	else
		FAILM("held, not said, or the root left mapped");

	/*
	 * marcob's root, its /etc a link out of it to a directory here:
	 * refused before anything is made through it; then put back.
	 */
	TEST("swmtool add refused: a root whose /etc is a link out of it");
	at("etcout", got, sizeof(got));
	puts_to(pf, "marcob cherry12\n", 0600);
	av[6] = (char *)users[1];
	ok = mkdir(got, 0700) == 0 &&
	    root_etc(smnt, master, roots[1], got) == 0 &&
	    run_log("la11", NULL, NULL, av) == 1 &&
	    logged("la11", "add: sandbox") &&
	    !logged_quiet("la11", "xbps: done") && no_mappers();
	/* Put back either way; the directory empty: nothing made there. */
	ok = root_etc(smnt, master, roots[1], NULL) == 0 && rmdir(got) == 0 &&
	    ok;
	puts_to(pf, "marco banana12\n", 0600);
	av[6] = (char *)users[0];
	if (ok)
		PASS();
	else
		FAILM("taken, or something made through the link");

	/* swmtool open and close, in a child: its mounts never reach here. */
	{
		pid_t	op = -1;
		ssize_t	n = -1;
		int	st, pp[2], r[2] = { (1 << OPEN_LEGS) - 1, 0 };

		(void)fflush(stdout);
		if (pipe2(pp, O_CLOEXEC) == 0) {
			if ((op = fork()) == 0) {
				(void)close(pp[0]);
				r[0] = open_legs(espdev, smnt, store, master,
				    roots, home, wm[2]);
				r[1] = open_skip;
				(void)fflush(stdout);
				_exit(write(pp[1], r, sizeof(r)) != sizeof(r));
			}
			(void)close(pp[1]);
			if (op > 0)
				n = read(pp[0], r, sizeof(r));
			(void)close(pp[0]);
		}
		if (op < 0 || waitpid(op, &st, 0) != op || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0 || n != (ssize_t)sizeof(r)) {
			r[0] = (1 << OPEN_LEGS) - 1;
			r[1] = 0;
		}
		for (k = 0; k < OPEN_LEGS; k++) {
			TEST(open_leg[k]);
			if (r[1] & 1 << k)
				SKIPM("no /dev/kvm, or no ttvm here");
			else if (r[0] & 1 << k)
				FAILM("see the lo* logs");
			else
				PASS();
		}
	}

	/* marco's config sealed anew naming no root, then put back. */
	TEST("swmtool add refused: a config that names no root");
	at("addesp", got, sizeof(got));
	ok = mkdir(got, 0700) == 0 &&
	    config_noroot(espdev, got, master, &was, &wlen) == 0 &&
	    run_log("la8", NULL, NULL, av) == 1 &&
	    logged("la8", "no root: refused") &&
	    !logged_quiet("la8", "xbps: done") && no_mappers();
	ok = config_noroot(espdev, got, master, &was, &wlen) == 0 && ok;
	(void)rmdir(got);
	free(was);
	(void)unsetenv("SWM_EFI");
	(void)unsetenv("SWM_STORE");
	(void)unsetenv("SWM_XBPS");
	explicit_bzero(pf, sizeof(pf));
	/* This test's reads moved the store's times: given back. */
	(void)stamp_store(smnt);
	dom0_umount(smnt, &dcs);
	if (ok)
		PASS();
	else
		FAILM("taken, or not put back");
}

/* Is a loop device backed by a file whose path holds s? */
static int
loops_on(const char *s)
{
	char	 line[1024];
	FILE	*f;
	int	 found = 0;

	if ((f = popen("losetup -a", "r")) == NULL)
		return (1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, s) != NULL)
			found = 1;
	(void)pclose(f);
	return (found);
}

/* A mount point provision makes: PROVISION_MNT_TEMPLATE, filled in. */
typedef char	prov_mnt[sizeof(PROVISION_MNT_TEMPLATE)];
/* Mount points recorded, at most: an install holds two (swmdata, an image). */
#define MNT_MAX		8
/* The wait for an install to reach its fill, in tenths of a second. */
#define HOLD_TRIES	3000
#define HOLD_POLL_US	100000	/* the ready wait's step */
#define LEFT_TRIES       50      /* what a killed install left: a try each step
#*/

static int
is_prov_mnt(const char *s)
{
	size_t	stem;

	stem = strcspn(PROVISION_MNT_TEMPLATE, "X");
	return (strlen(s) == sizeof(prov_mnt) - 1 &&
	    strncmp(s, PROVISION_MNT_TEMPLATE, stem) == 0);
}

/*
 * The mounts in pid's namespace, by its /proc/<pid>/mountinfo: into *nmnt
 * those at a mount point provision makes (field 5), the first max of them
 * recorded into pts; into *nesp those of the device esp (the source, past
 * the " - ").  0, or -1 if unread.
 */
static int
mounts_of(pid_t pid, const char *esp, int *nmnt, int *nesp, prov_mnt *pts,
    int max)
{
	FILE	*f;
	char	 path[64], pt[256], src[256], *line = NULL, *s;
	size_t	 cap = 0;

	(void)snprintf(path, sizeof(path), "/proc/%ld/mountinfo", (long)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	*nmnt = *nesp = 0;
	while (getline(&line, &cap, f) > 0) {
		if (sscanf(line, "%*s %*s %*s %*s %255s", pt) == 1 &&
		    is_prov_mnt(pt)) {
			if (*nmnt < max)
				memcpy(pts[*nmnt], pt, sizeof(pts[0]));
			(*nmnt)++;
		}
		if ((s = strstr(line, " - ")) != NULL &&
		    sscanf(s + 3, "%*s %255s", src) == 1 &&
		    strcmp(src, esp) == 0)
			(*nesp)++;
	}
	free(line);
	(void)fclose(f);
	return (0);
}

/*
 * The stand-in host, in a child of this test: a mount namespace whose / is
 * shared all the way down, as a systemd host's is, in peer groups of its
 * own (made private first: nothing reaches the real host).  From it, av
 * (swmtool install) in a process group of its own, its fill stand-in
 * touching ready, then holding its image.  Once it holds: none of the
 * installer's mounts is in this namespace -- a lay-down that took no
 * namespace of its own, or left its mounts shared, puts them here -- and
 * the installer's own table shows them (the check can see a mount at all).
 * To wfd, its pid, then the mount points recorded from its table, one a
 * line; then its group is killed.  0 when all of that held; -1.
 */
static int
standin_host(char *const av[], const char *log, const char *esp,
    const char *ready, int wfd)
{
	prov_mnt	pts[MNT_MAX];
	pid_t		pid;
	siginfo_t	si;
	int		i, tries, gone = 0, ok = 0;
	int		here = -1, hesp = -1, its = -1, iesp = -1;

	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_SHARED, NULL) != 0) {
		warn("the stand-in host's namespace");
		return (-1);
	}
	if ((pid = spawn_log(log, "rel", "fill-hold", av, 1)) < 0)
		return (-1);
	(void)dprintf(wfd, "%ld\n", (long)pid);
	for (tries = 0; tries < HOLD_TRIES && access(ready, F_OK) != 0;
	    tries++) {
		/* Gone, but not reaped: its group is held until the kill. */
		si.si_pid = 0;
		if (waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG |
		    WNOWAIT) == 0 && si.si_pid == pid) {
			gone = 1;
			break;
		}
		(void)usleep(HOLD_POLL_US);
	}
	if (!gone && access(ready, F_OK) == 0 &&
	    mounts_of(getpid(), esp, &here, &hesp, NULL, 0) == 0 &&
	    mounts_of(pid, esp, &its, &iesp, pts, MNT_MAX) == 0) {
		for (i = 0; i < its && i < MNT_MAX; i++)
			(void)dprintf(wfd, "%s\n", pts[i]);
		ok = here == 0 && hesp == 0 && its > 0 && iesp > 0;
	}
	if (!ok)
		printf("\n    %s here %d (the ESP %d), the installer's %d "
		    "(the ESP %d)\n", gone ? "gone before its fill;" : "",
		    here, hesp, its, iesp);
	(void)kill(-pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);
	return (ok ? 0 : -1);
}

/*
 * Close pid's provision mappings (swmimg-<pid>-<idx>, swmdata-<pid>:
 * provision.c's names) still there; how many there were, or -1.
 */
static int
close_maps_of(pid_t pid)
{
	DIR		*d;
	struct dirent	*de;
	char		 img[32], data[32], cmd[320];
	int		 n = 0;

	(void)snprintf(img, sizeof(img), "swmimg-%ld-", (long)pid);
	(void)snprintf(data, sizeof(data), "swmdata-%ld", (long)pid);
	if ((d = opendir("/dev/mapper")) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, img, strlen(img)) != 0 &&
		    strcmp(de->d_name, data) != 0)
			continue;
		n++;
		(void)snprintf(cmd, sizeof(cmd), "cryptsetup close '%s' "
		    ">/dev/null 2>&1", de->d_name);
		(void)system(cmd);
	}
	(void)closedir(d);
	return (n);
}

/*
 * What the install killed halfway (pid) left, cleaned: a killed provision
 * closes nothing, so its mappings are closed here -- one closes only once
 * no mount, in any namespace, holds it -- and the ESP is free (no mount
 * holds it either); tried a while.  Then its mount points, exactly those
 * recorded, never a glob: an rmdir detaches another namespace's mount on
 * it.  1 when all of it went.
 */
static int
killed_left(pid_t pid, const char *esp, prov_mnt *pts, int npts)
{
	int	i, fd, tries, n = -1, free_esp = 0, ok;

	for (tries = 0; tries < LEFT_TRIES; tries++) {
		n = close_maps_of(pid);
		if ((fd = open(esp, O_RDONLY | O_EXCL | O_CLOEXEC)) >= 0) {
			(void)close(fd);
			free_esp = 1;
		}
		if (n == 0 && free_esp)
			break;
		(void)usleep(HOLD_POLL_US);
	}
	if (!(ok = n == 0 && free_esp))
		printf("\n    left: %d mapping(s), the ESP %s\n", n,
		    free_esp ? "free" : "held");
	for (i = 0; i < npts; i++)
		if (rmdir(pts[i]) != 0) {
			printf("\n    rmdir %s: %s\n", pts[i], strerror(errno));
			ok = 0;
		}
	return (ok);
}

/*
 * How many regular files in store have names of namelen and are size
 * bytes (-1: any size); -1 if store does not open.
 */
static int
store_blobs_of(const char *store, size_t namelen, off_t size)
{
	struct dirent	*de;
	struct stat	 sb;
	char		 p[700];
	DIR		*d;
	int		 n = 0;

	if ((d = opendir(store)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strlen(de->d_name) != namelen)
			continue;
		(void)snprintf(p, sizeof(p), "%s/%s", store, de->d_name);
		if (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) &&
		    (size < 0 || sb.st_size == size))
			n++;
	}
	(void)closedir(d);
	return (n);
}

/*
 * The share blobs in store (names of KEYS_BLOB_NAME_LEN, a share blob's
 * size sealed): how many; -1 if the store does not open.  Beside them
 * each world's record, one size too (store_places); a kernel store, an
 * image of a name that long, is neither size.
 */
static int
store_blobs(const char *store)
{
	return (store_blobs_of(store, KEYS_BLOB_NAME_LEN,
	    KEYS_SHARE_BLOB_LEN + KEYS_BLOB_OVERHEAD));
}

/*
 * The worlds' kernel stores in store (keys_blob_name(master,
 * KEYS_BLOB_KERNELS), as a world's image), m share_legs' six masters,
 * a world's A and B one: how many are there.  A release with VM kernels
 * lays one a world; one without, none.
 */
static int
store_kernels(const char *store, uint8_t m[6][KEYS_MASTER_LEN])
{
	static const int	w[4] = { 0, 2, 4, 5 };
	struct stat		sb;
	char			nm[KEYS_BLOB_NAME_LEN + 1], p[700];
	int			i, n = 0;

	for (i = 0; i < 4; i++)
		if (keys_blob_name(m[w[i]], KEYS_BLOB_KERNELS, NULL, nm) == 0 &&
		    snprintf(p, sizeof(p), "%s/%s", store, nm) > 0 &&
		    lstat(p, &sb) == 0 && S_ISREG(sb.st_mode))
			n++;
	return (n);
}

/*
 * master's kernel store in store: named by it (KEYS_BLOB_KERNELS), opened
 * by keys_data_key of that name, the release's kernels laid whole in it:
 * the index want byte for byte, its two blobs, no .new.  1 if so, else 0.
 */
static int
kernels_laid(const char *store, const uint8_t master[KEYS_MASTER_LEN],
    const uint8_t *want, size_t wlen)
{
	struct dmcrypt	 dc;
	uint8_t		 key[KEYS_DATA_KEY_LEN], *got;
	char		 nm[KEYS_BLOB_NAME_LEN + 1], img[700], mnt[256];
	char		 p[700];
	size_t		 glen;
	int		 ok;

	ok = keys_blob_name(master, KEYS_BLOB_KERNELS, NULL, nm) == 0 &&
	    snprintf(img, sizeof(img), "%s/%s", store, nm) > 0 &&
	    keys_data_key(master, nm, key) == 0 && dom0_mount(img, key, "kern",
	    &dc, mnt, sizeof(mnt)) == 0;
	explicit_bzero(key, sizeof(key));
	if (!ok)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/" KERNELS_DIR "/index", mnt);
	got = slurp(p, &glen);
	ok = got != NULL && glen == wlen && memcmp(got, want, wlen) == 0;
	free(got);
	(void)snprintf(p, sizeof(p), "%s/" KERNELS_DIR ".new", mnt);
	ok = ok && access(p, F_OK) != 0;
	(void)snprintf(p, sizeof(p), "%s/" KERNELS_DIR, mnt);
	ok = ok && entries_of(p) == 4;
	dom0_umount(mnt, &dc);
	return (ok);
}

/* The worlds' records in store, one a world, all of one size: how many. */
static int
store_places(const char *store)
{
	return (store_blobs_of(store, KEYS_BLOB_NAME_LEN,
	    KEYS_PLACE_REC_LEN + KEYS_BLOB_OVERHEAD));
}

/*
 * swmtool points --share on the share world's disk (dev, its ESP
 * unmounted, swmdata at smnt): ab's share (label, under ab's master m)
 * given a point of the hour before, then changed; points --share lists
 * it, --back 1 puts it in place of the share, the share as it was this
 * hour's point, the image's owner and mode kept; rescue's world has no
 * share, refused.  1 when so.
 */
static int
share_back_legs(const char *dev, const char *smnt,
    const uint8_t m[KEYS_MASTER_LEN], const char *label)
{
	struct stat	sb, sa;
	char		st[600], d[KEYS_TT_DIR_LEN + 1], tt[300], pp[400];
	char		ho[POINTS_HOUR_LEN + 1], h[POINTS_HOUR_LEN + 1];
	char		espdev[96], lab[SESSION_IMAGE_LABEL_MAX + 1], pf[600];
	char		ef[600];
	uint64_t	s_old = 0, s_new = 0, s = 0;
	int		in = -1, fd, ok;

	(void)snprintf(lab, sizeof(lab), "%.*s", 2 * APPLIANCE_LABEL_BYTES,
	    label);
	(void)snprintf(st, sizeof(st), "%s/images", smnt);
	(void)snprintf(espdev, sizeof(espdev), "%sp1", dev);
	/* swmtool's credential file: the user's one line alone. */
	at("pwsb", pf, sizeof(pf));
	puts_to(pf, "marco banana12\n", 0600);
	ok = keys_tt_dir(m, POINTS_SHARE, d) == 0 &&
	    points_hour(time(NULL), h) == 0 &&
	    points_hour(time(NULL) - 3600, ho) == 0 &&
	    (in = open(st, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    fstatat(in, lab, &sb, 0) == 0 &&
	    (mkdirat(in, POINTS_STORE_DIR, 0700) == 0 || errno == EEXIST);
	(void)snprintf(tt, sizeof(tt), "%s/%s", POINTS_STORE_DIR, d);
	(void)snprintf(pp, sizeof(pp), "%s/%s", tt, ho);
	ok = ok && (mkdirat(in, tt, 0700) == 0 || errno == EEXIST) &&
	    file_copy(in, lab, pp) == 0 && file_sum(in, pp, &s_old) == 0 &&
	    (fd = openat(in, lab, O_WRONLY | O_CLOEXEC)) >= 0 &&
	    pwrite(fd, "changed", 7, 16 << 20) == 7 && close(fd) == 0 &&
	    file_sum(in, lab, &s_new) == 0 && s_new != s_old;
	/* The ESP where a test's swmtool mounts it: never /efi here. */
	at("efisb", ef, sizeof(ef));
	(void)mkdir(ef, 0700);
	(void)setenv("SWM_EFI", ef, 1);
	(void)setenv("SWM_STORE", st, 1);
	ok = ok && run_log("lsb0", NULL, NULL, (char *[]){ swmtool, w_points,
	    (char *)"--share", w_esp, espdev, w_passwords, pf, (char *)"marco",
	    NULL }) == 0 && logged("lsb0", "   1  ");
	ok = ok && run_log("lsb1", NULL, NULL, (char *[]){ swmtool, w_points,
	    (char *)"--share", w_back, (char *)"1", w_esp, espdev,
	    w_passwords, pf, (char *)"marco", NULL }) == 0 &&
	    logged("lsb1", "share is point 1's") &&
	    file_sum(in, lab, &s) == 0 && s == s_old &&
	    fstatat(in, lab, &sa, 0) == 0 && sa.st_uid == sb.st_uid &&
	    sa.st_gid == sb.st_gid && sa.st_mode == sb.st_mode;
	(void)snprintf(pp, sizeof(pp), "%s/%s", tt, h);
	ok = ok && file_sum(in, pp, &s) == 0 && s == s_new;
	puts_to(pf, "rescue rescue12\n", 0600);
	ok = ok && run_log("lsb2", NULL, NULL, (char *[]){ swmtool, w_points,
	    (char *)"--share", w_esp, espdev, w_passwords, pf,
	    (char *)"rescue", NULL }) == 1 &&
	    logged("lsb2", "world has no share");
	/*
	 * swmtool passwd with swmdata open: ab's place record (a USB
	 * place, its header under the password now) re-wrapped at once:
	 * pending, new keys and generation, the era before kept, a header
	 * the new password opens and the old not, holding the home key
	 * and label the old one held (the record keeps neither), the new
	 * password's screen hash (so the lock screen's re-wrap does
	 * nothing).
	 */
	if (ok) {
		static struct keys_place_rec	r, nr;
		struct keys_place		q, q2;
		uint8_t				hk[KEYS_HOME_KEY_LEN];
		uint8_t				tm[KEYS_MASTER_LEN];
		uint8_t				sh[KEYS_SCREEN_HASH_LEN];
		char				ad[KEYS_TT_DIR_LEN + 1];
		int				dfd = -1;

		memset(&r, 0, sizeof(r));
		memset(hk, 0x5c, sizeof(hk));
		r.kind = KEYS_PLACE_USB;
		(void)snprintf(r.addr, sizeof(r.addr), "usb:1234/backups/ab");
		ok = keys_tt_dir(m, "ab", ad) == 0 &&
		    keys_tt_master(m, ad, tm) == 0 &&
		    keys_place_new(&r.place, hk, "home") == 0 &&
		    keys_place_header(&r.place, "banana12", r.hdr,
		    sizeof(r.hdr)) == sizeof(r.hdr) &&
		    snprintf(pp, sizeof(pp), "%s/%s", POINTS_STORE_DIR, ad) >
		    0 && (mkdirat(in, pp, 0700) == 0 || errno == EEXIST) &&
		    (dfd = openat(in, pp, O_RDONLY | O_DIRECTORY |
		    O_CLOEXEC)) >= 0 && place_rec_store(dfd, PLACE_REC, tm,
		    &r) == 0;
		puts_to(pf, "marco banana12\nmarco kiwi1234\n", 0600);
		ok = ok && run_log("lsb3", NULL, NULL, (char *[]){ swmtool,
		    w_passwd, w_esp, espdev, w_passwords, pf, NULL }) == 0 &&
		    logged("lsb3", "1 place to new password") &&
		    place_rec_load(dfd, PLACE_REC, tm, &nr) == 0 &&
		    (nr.flags & KEYS_PLACE_PENDING) && nr.place.gen == 2 &&
		    memcmp(nr.old, r.place.master, sizeof(nr.old)) == 0 &&
		    memcmp(nr.old_manifest, r.place.manifest,
		    sizeof(nr.old_manifest)) == 0 &&
		    memcmp(nr.place.manifest, r.place.manifest,
		    sizeof(nr.place.manifest)) != 0 &&
		    keys_place_open(nr.hdr, sizeof(nr.hdr), "kiwi1234", NULL,
		    &q) == 0 && memcmp(q.home, hk, sizeof(hk)) == 0 &&
		    strcmp(q.label, "home") == 0 &&
		    keys_place_open(nr.hdr, sizeof(nr.hdr), "banana12", NULL,
		    &q2) == -1 &&
		    keys_screen_hash(m, "kiwi1234", sh) == 0 &&
		    memcmp(nr.screen, sh, sizeof(sh)) == 0;
		if (dfd >= 0)
			(void)close(dfd);
		explicit_bzero(&r, sizeof(r));
		explicit_bzero(&nr, sizeof(nr));
		explicit_bzero(&q, sizeof(q));
		explicit_bzero(hk, sizeof(hk));
		explicit_bzero(tm, sizeof(tm));
	}
	(void)unsetenv("SWM_STORE");
	(void)unsetenv("SWM_EFI");
	(void)rmdir(ef);
	if (in >= 0)
		(void)close(in);
	/* Each log said whole when a leg failed: a want of none prints it. */
	if (!ok)
		(void)(logged("lsb0", "\x01") + logged("lsb1", "\x01") +
		    logged("lsb2", "\x01") + logged("lsb3", "\x01"));
	return (ok);
}

/*
 * As root: a share a world (SHARE_EXTRA, work and ab, each its own)
 * laid down on a loop disk with no swap.  Each slot's config carries the
 * share keys only in a sharing world; the store holds one share blob a
 * world, one size, each opening under its master: work's to its own
 * key and label, ab's to another, rescue's and the decoy's to none;
 * beside them one world's record a world, one size, and no other blob;
 * ab's does not open under rescue's master; the blobs
 * keep the images' one modify time (reading them moves their access
 * time); the share image opens with the key, its top root's, the share
 * group's, 3770.  Nothing is left mapped.
 */
static void
share_legs(void)
{
	static const char *const	u[6] = { "ann", "annb", "marco",
	    "marcob", "rescue", "decoy" };
	static const char *const	pwd[6] = { "apple123", "grape123",
	    "banana12", "cherry12", "rescue12", "decoy123" };
	static const char		sh[] = "share_dir\t\t= /share\n"
	    "share_gid\t\t= 510000\n";
	uint8_t				m[6][KEYS_MASTER_LEN];
	uint8_t				disk[KEYS_DISK_KEY_LEN];
	static const uint8_t		none[KEYS_SHARE_BLOB_LEN];
	uint8_t				pt[6][KEYS_SHARE_BLOB_LEN];
	uint8_t				*blob, *opened;
	struct keys_config		cfg;
	struct dmcrypt			dcs, dci;
	struct stat			sb, si;
	char				dev[64], p[600], esp[600], smnt[256];
	char				mnt2[256], name[KEYS_BLOB_NAME_LEN + 1];
	char				pw[512], buf[8192], conf[4096];
	ssize_t				n[6];
	size_t				i, len, olen, pl = 0;
	int				ok, sok = 0, bok = 0;

	TEST("a share: its keys in its worlds' configs, sealed in the store");
	for (i = 0; i < 6; i++)
		pl += (size_t)snprintf(pw + pl, sizeof(pw) - pl, "%s %s\n",
		    u[i], pwd[i]);
	at("pwsh", p, sizeof(p));
	put(p, pw, pl, 0600);
	ok = loop_disk("dsh.img", 512, dev, sizeof(dev)) == 0;
	if (!ok) {
		FAILM("no loop disk");
		return;
	}
	answer_at("sh.conf", "us", dev, "UTC", REPO,
	    SHARE_EXTRA "swap = none\n");
	ok = install("sh.conf", "pwsh", "rel", "fill", "lsh", 0) == 0;
	at("espsh", esp, sizeof(esp));
	(void)mkdir(esp, 0700);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	for (i = 0; ok && i < 6; i++) {
		ok = unwrap(esp, u[i], pwd[i], m[i]) == 0 &&
		    (len = (size_t)open_blob(esp, m[i], KEYS_BLOB_CONFIG, u[i],
		    (uint8_t *)buf, sizeof(buf) - 1)) > 0 &&
		    keys_config_parse((uint8_t *)buf, len, &cfg) == 0 &&
		    cfg.len[KEYS_CONFIG_CONF] < sizeof(conf);
		if (!ok)
			break;
		memcpy(conf, cfg.f[KEYS_CONFIG_CONF],
		    cfg.len[KEYS_CONFIG_CONF]);
		conf[cfg.len[KEYS_CONFIG_CONF]] = '\0';
		ok = (strstr(conf, sh) != NULL) == (i < 4) &&
		    (strstr(conf, "session_share[") != NULL) == (i < 4);
	}
	ok = ok && open_blob(esp, m[0], KEYS_BLOB_DISK, NULL, disk,
	    sizeof(disk)) == KEYS_DISK_KEY_LEN;
	(void)umount(esp);
	/* swmdata is partition 2: no swap. */
	(void)snprintf(p, sizeof(p), "%sp2", dev);
	ok = ok && dom0_mount(p, disk, "swmsh", &dcs, smnt, sizeof(smnt)) ==
	    0;
	if (ok) {
		(void)snprintf(p, sizeof(p), "%s/images", smnt);
		for (i = 0; i < 6; i++)
			n[i] = open_blob(p, m[i], KEYS_BLOB_SHARE, NULL, pt[i],
			    sizeof(pt[i]));
		/*
		 * Every world's blob opens, one length: work's and ab's (A/B
		 * slots, one master each) each to its own key and label, no
		 * world's the other's; rescue's and the decoy's to none; the
		 * store holds one blob a world.
		 */
		for (i = 0, ok = 1; i < 6; i++)
			ok = ok && n[i] == KEYS_SHARE_BLOB_LEN;
		ok = ok && memcmp(pt[0], pt[2], KEYS_SHARE_KEY_LEN) != 0 &&
		    memcmp(pt[0] + KEYS_SHARE_KEY_LEN,
		    pt[2] + KEYS_SHARE_KEY_LEN,
		    KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN) != 0 &&
		    memcmp(pt[2], none, KEYS_SHARE_KEY_LEN) != 0 &&
		    memcmp(pt[0], pt[1], sizeof(pt[0])) == 0 &&
		    memcmp(pt[2], pt[3], sizeof(pt[0])) == 0 &&
		    memcmp(pt[0], none, KEYS_SHARE_KEY_LEN) != 0 &&
		    strnlen((char *)pt[0] + KEYS_SHARE_KEY_LEN,
		    SESSION_IMAGE_LABEL_MAX) == 2 * APPLIANCE_LABEL_BYTES &&
		    memcmp(pt[4], none, sizeof(none)) == 0 &&
		    memcmp(pt[5], none, sizeof(none)) == 0 &&
		    store_blobs(p) == 4 && store_places(p) == 4 &&
		    store_blobs_of(p, KEYS_BLOB_NAME_LEN, -1) == 8 +
		    store_kernels(p, m);
		/* ab's blob, read by rescue's master: it does not open. */
		ok = ok && keys_blob_name(m[2], KEYS_BLOB_SHARE, NULL, name) ==
		    0 && snprintf(p, sizeof(p), "%s/images/%s", smnt,
		    name) > 0 && (blob = slurp(p, &len)) != NULL;
		if (ok) {
			ok = keys_blob_open(m[4], name, blob, len, &opened,
			    &olen) != 0 && stat(p, &sb) == 0;
			free(blob);
		}
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/images/%.*s", smnt,
			    2 * APPLIANCE_LABEL_BYTES,
			    (char *)pt[0] + KEYS_SHARE_KEY_LEN);
			ok = stat(p, &si) == 0 &&
			    sb.st_mtim.tv_sec == si.st_mtim.tv_sec &&
			    sb.st_mtim.tv_nsec == si.st_mtim.tv_nsec;
		}
		sok = ok && dom0_mount(p, pt[0], "sharesh", &dci, mnt2,
		    sizeof(mnt2)) == 0;
		ok = sok && stat(mnt2, &sb) == 0 && sb.st_uid == 0 &&
		    sb.st_gid == APPLIANCE_SHARE_GID &&
		    (sb.st_mode & 07777) == 03770;
		if (sok)
			dom0_umount(mnt2, &dci);
		if (ok)
			bok = share_back_legs(dev, smnt, m[2],
			    (char *)pt[2] + KEYS_SHARE_KEY_LEN);
		dom0_umount(smnt, &dcs);
	}
	loop_free(dev);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(pt, sizeof(pt));
	explicit_bzero(disk, sizeof(disk));
	if (ok && no_mappers())
		PASS();
	else {
		at("lsh", p, sizeof(p));
		if ((blob = slurp(p, &len)) != NULL) {
			printf("\n%s", (char *)blob);
			free(blob);
		}
		FAILM("the share, its blobs or its configs are wrong");
	}
	TEST("swmtool points --share: the share's points listed, rolled back "
	    "to one, the share as it was this hour's point, its owner kept; "
	    "a world with none refused; swmtool passwd with swmdata open: "
	    "the world's place re-wrapped at once, pending");
	if (bok)
		PASS();
	else
		FAILM("see lsb0 to lsb2");
}

#define IMAGE_KEY	"session_image["
#define HOME_KEY	"session_home["

/*
 * The next image label conf names from l on, a session_image or
 * session_home line's past its last '/': its start into *lab, its
 * length into *len.  The rest of conf past it, or NULL: none.
 */
static const char *
conf_label_next(const char *l, const char **lab, size_t *len)
{
	const char	*b, *e;

	for (; *l != '\0'; l = *e == '\0' ? e : e + 1) {
		e = l + strcspn(l, "\n");
		if ((strncmp(l, IMAGE_KEY, sizeof(IMAGE_KEY) - 1) == 0 ||
		    strncmp(l, HOME_KEY, sizeof(HOME_KEY) - 1) == 0) &&
		    (b = memrchr(l, '/', (size_t)(e - l))) != NULL) {
			*lab = b + 1;
			*len = (size_t)(e - b - 1);
			return (e);
		}
	}
	return (NULL);
}

/*
 * conf's images made another world's: each label's hex digits the next
 * (f to 0), so no image it names is one on this box.
 */
static void
labels_other(char *conf)
{
	const char	*l = conf, *lab;
	char		*d;
	size_t		 len, i;

	while ((l = conf_label_next(l, &lab, &len)) != NULL)
		for (d = conf + (lab - conf), i = 0; i < len; i++)
			d[i] = d[i] == 'f' ? '0' : d[i] == '9' ? 'a' : d[i] + 1;
}

/* Is every image conf names in store (there), or none of them (!there)? */
static int
conf_images_in(const char *conf, const char *store, int there)
{
	const char	*l = conf, *lab;
	char		 p[700];
	size_t		 len;

	while ((l = conf_label_next(l, &lab, &len)) != NULL) {
		(void)snprintf(p, sizeof(p), "%s/%.*s", store, (int)len, lab);
		if ((access(p, F_OK) == 0) != there)
			return (0);
	}
	return (1);
}

/*
 * The world's file of master m at the test's dir/<name>: st's state
 * (keys_world_state_build strips its record) sealed under m and home.
 * The plaintext wiped either way.  0, or -1.
 */
static int
world_file_at(const char *name, const uint8_t m[KEYS_MASTER_LEN],
    const uint8_t home[KEYS_HOME_KEY_LEN], struct keys_world_state *st)
{
	static uint8_t	pt[KEYS_WORLD_PT_LEN], wf[KEYS_WORLD_LEN];
	char		p[600];
	size_t		n, wl = 0;

	memset(pt, 0, sizeof(pt));
	if ((n = keys_world_state_build(st, pt + KEYS_WORLD_BODY_HDR,
	    KEYS_WORLD_BODY_LEN)) != 0)
		wl = keys_world_seal(m, home, 7, pt, n, wf, sizeof(wf));
	explicit_bzero(pt, sizeof(pt));
	if (wl != KEYS_WORLD_LEN)
		return (-1);
	at(name, p, sizeof(p));
	put(p, wf, wl, 0600);
	return (0);
}

/*
 * A held GPU's record or note of kind under master, in smnt's gpu, as
 * the monitor reads them (gpu_rom.h): sealed to its name, its plaintext
 * the size of a note; the name into name.  0, or -1.
 */
static int
gpu_rec_plant(const char *smnt, const uint8_t master[KEYS_MASTER_LEN],
    int kind, char name[KEYS_BLOB_NAME_LEN + 1])
{
	uint8_t	pt[GPU_ROM_NOTE_LEN], out[GPU_ROM_NOTE_LEN +
	    KEYS_BLOB_OVERHEAD];
	char	p[700];
	size_t	n;
	int	fd, rc = -1;

	memset(pt, 0x5a, sizeof(pt));
	if (keys_blob_name(master, kind, "0000:01:00.0 10de:28b8 1458:4108",
	    name) != 0 || (n = keys_blob_seal(master, name, pt, sizeof(pt),
	    out, sizeof(out))) == 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s/%s", smnt, SESSION_GPU_DIR, name);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0)
		return (-1);
	if (write(fd, out, n) == (ssize_t)n)
		rc = 0;
	(void)close(fd);
	return (rc);
}

/* Do the GPU at rom and the NIC at nic each have a record under master? */
static int
approvals_under(int gfd, const uint8_t master[KEYS_MASTER_LEN],
    const struct gpu_rom_id *rom, const struct gpu_rom_id *nic)
{
	struct gpu_rom_rec	r;
	struct gpu_nic_rec	n;

	return (gpu_rom_rec_read(gfd, master, rom, &r) == 0 &&
	    gpu_nic_rec_read(gfd, master, nic, &n) == 0);
}

/*
 * swmtool place world (swmtool.8, "A dead box, a new box"), no VM: a new
 * install's world ab, never booted, made a dead box's world again from
 * that world's file (--world-file, a TEST build's), opened by its
 * recovery phrase typed on a terminal.  Its slots unwrap to the dead
 * box's master; its config, home key, record (the settings and Wi-Fi) are
 * the file's; the disk key is the box's; its home made, its other images
 * empty files, its kernel store laid; this box's GPU and NIC approvals
 * sealed again under its master; the install's blobs, images, GPU records
 * and journal gone, rescue's record kept; again, its own already.  First,
 * a file under another world's master on the box (rescue's): refused, the
 * ESP as it was.  The run cut off before keys.wrap and past it
 * (SWM_CRASH), each finished by the next run's reclaim.
 */
static void
rekey_legs(struct built *b)
{
	static struct keys_world_state	st;
	static uint8_t			cb[KEYS_CONFIG_MAX], rb[KEYS_PLACE_REC_LEN];
	static char			conf[KEYS_CONFIG_CONF_MAX + 1];
	static char			oconf[KEYS_CONFIG_CONF_MAX + 1];
	static struct tty_leg		tl;
	struct keys_config		cfg;
	struct keys_place_rec		rec;
	struct dmcrypt			dcs;
	struct gpu_rom_rec		gr, grd;
	struct gpu_nic_rec		gnr, gnd;
	uint8_t				genv[KEYS_BLOB_OVERHEAD +
					    GPU_ROM_NOTE_LEN];
	uint8_t				mn[KEYS_MASTER_LEN], mo[KEYS_MASTER_LEN];
	uint8_t				mr[KEYS_MASTER_LEN], got[KEYS_MASTER_LEN];
	uint8_t				hk[KEYS_HOME_KEY_LEN];
	uint8_t				hb[KEYS_HOME_KEY_LEN];
	uint8_t				disk[KEYS_DISK_KEY_LEN];
	uint8_t				db[KEYS_DISK_KEY_LEN];
	uint8_t				pk[KEYS_PHRASE_KEY_LEN];
	uint8_t				*ix;
	char				dev[64], p[600], esp[600], efi[600];
	char				smnt[256], store[300], pf[600], nf[600];
	char				wfo[600], wfr[600], fill[600];
	char				ad[700], ks[700];
	char				kn[KEYS_BLOB_NAME_LEN + 1];
	char				gn[4][KEYS_BLOB_NAME_LEN + 1];
	char				words[2][KEYS_PHRASE_MAX];
	char				*av[16];
	const char			*typed[1];
	uint64_t			h0;
	size_t				ixlen, gl;
	ssize_t				n;
	int				ok, mounted = 0, rc, gfd = -1;

	TEST("swmtool place world: a new install made the dead box's world "
	    "by its phrase, cut off and run again; another world's refused; "
	    "again, its own already");
	memset(&st, 0, sizeof(st));
	passwords_at("pwwr", 0600, 0);
	ok = loop_disk("dwr.img", 512, dev, sizeof(dev)) == 0;
	if (!ok) {
		FAILM("no loop disk");
		return;
	}
	answer_at("wr.conf", "us", dev, "UTC", REPO, EXTRA_DEFAULT
	    "swap = none\n");
	ok = install("wr.conf", "pwwr", "rel", "fill", "lwr", 0) == 0;
	at("espwr", esp, sizeof(esp));
	at("efiwr", efi, sizeof(efi));
	(void)mkdir(esp, 0700);
	(void)mkdir(efi, 0700);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	/* The install's: ab's master, rescue's, ab's config and the disk key. */
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	ok = ok && unwrap(esp, users[0], passes[0], mn) == 0 &&
	    unwrap(esp, users[2], passes[2], mr) == 0 &&
	    (n = open_blob(esp, mn, KEYS_BLOB_CONFIG, users[0], cb,
	    sizeof(cb))) > 0 && keys_config_parse(cb, (size_t)n, &cfg) == 0 &&
	    cfg.len[KEYS_CONFIG_CONF] < sizeof(conf) &&
	    open_blob(esp, mn, KEYS_BLOB_DISK, NULL, disk, sizeof(disk)) ==
	    KEYS_DISK_KEY_LEN;
	if (ok) {
		memcpy(oconf, cfg.f[KEYS_CONFIG_CONF],
		    cfg.len[KEYS_CONFIG_CONF]);
		oconf[cfg.len[KEYS_CONFIG_CONF]] = '\0';
	}
	(void)umount(esp);
	/*
	 * The dead box's world: its own master, home key and images, a
	 * place's record with settings and a network, its hostname.
	 */
	(void)strlcpy(conf, oconf, sizeof(conf));
	labels_other(conf);
	ok = ok && strcmp(conf, oconf) != 0 && getentropy(mo, sizeof(mo)) ==
	    0 && getentropy(hk, sizeof(hk)) == 0;
	/* swmdata is partition 2: no swap. */
	(void)snprintf(p, sizeof(p), "%sp2", dev);
	ok = ok && dom0_mount(p, disk, "swmwr", &dcs, smnt, sizeof(smnt)) ==
	    0;
	mounted = ok;
	(void)snprintf(store, sizeof(store), "%s/images", smnt);
	ok = ok && conf_images_in(oconf, store, 1) &&
	    conf_images_in(conf, store, 0);
	/*
	 * In swmdata's gpu, the install's: this box's approval of a GPU's
	 * ROM (gn[0]) and of a NIC (gn[1]), a held GPU's note (gn[2]).
	 * Rescue's record (gn[3]) beside them.
	 */
	memset(&gr, 0, sizeof(gr));
	(void)strlcpy(gr.id.addr, "0000:59:00.0", sizeof(gr.id.addr));
	gr.id.vendor = 0x1002;
	gr.id.device = 0x744c;
	gr.id.subvendor = 0x1458;
	gr.id.subdevice = 0x2408;
	gr.src = GPU_ROM_SRC_CARD;
	gr.len = gr.watched = 65536;
	memset(gr.sha, 0xa5, sizeof(gr.sha));
	gr.when = 1794355200;
	gr.how = GPU_ROM_HOW_INSTALL;
	memset(&gnr, 0, sizeof(gnr));
	(void)strlcpy(gnr.id.addr, "0000:02:00.0", sizeof(gnr.id.addr));
	gnr.id.vendor = 0x8086;
	gnr.id.device = 0x15f3;
	gnr.id.subvendor = 0x8086;
	gnr.group = 12;
	memset(gnr.kernel, 0x11, sizeof(gnr.kernel));
	memset(gnr.box, 0x22, sizeof(gnr.box));
	gnr.when = 1794355200;
	gnr.how = GPU_ROM_HOW_INSTALL;
	(void)snprintf(p, sizeof(p), "%s/%s", smnt, SESSION_GPU_DIR);
	ok = ok && (mkdir(p, 0700) == 0 || errno == EEXIST) &&
	    (gfd = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
	    (gl = gpu_rom_rec_seal(mn, &gr, gn[0], genv, sizeof(genv))) != 0;
	if (ok) {
		(void)snprintf(p, sizeof(p), "%s/%s/%s", smnt, SESSION_GPU_DIR,
		    gn[0]);
		put(p, genv, gl, 0600);
		ok = (gl = gpu_nic_rec_seal(mn, &gnr, gn[1], genv,
		    sizeof(genv))) != 0;
	}
	if (ok) {
		(void)snprintf(p, sizeof(p), "%s/%s/%s", smnt, SESSION_GPU_DIR,
		    gn[1]);
		put(p, genv, gl, 0600);
		ok = gpu_rec_plant(smnt, mn, KEYS_BLOB_GPU_NOTE, gn[2]) == 0 &&
		    gpu_rec_plant(smnt, mr, KEYS_BLOB_GPU, gn[3]) == 0;
	}
	st.rec.kind = KEYS_PLACE_USB;
	(void)snprintf(st.rec.addr, sizeof(st.rec.addr), "usb:1234/backups");
	ok = ok && keys_place_new(&st.rec.place, hk, "home-ab") == 0 &&
	    keys_place_header(&st.rec.place, "old-password", st.rec.hdr,
	    sizeof(st.rec.hdr)) == KEYS_PLACE_HDR_LEN;
	memcpy(st.rec.wifi[0].ssid, "home", 4);
	st.rec.wifi[0].ssid_len = 4;
	(void)strlcpy(st.rec.wifi[0].pass, "wifipass",
	    sizeof(st.rec.wifi[0].pass));
	st.rec.settings.speed = 3;
	st.rec.settings.tap = KEYS_SET_ON;
	st.conflen = strlen(conf);
	memcpy(st.conf, conf, st.conflen);
	memcpy(st.host, "deadbox", 7);
	st.hostlen = 7;
	at("wr.world", wfo, sizeof(wfo));
	at("wr.rescue", wfr, sizeof(wfr));
	ok = ok && world_file_at("wr.world", mo, hk, &st) == 0;
	/* The same world's file, under rescue's master. */
	ok = ok && world_file_at("wr.rescue", mr, hk, &st) == 0;
	keys_phrase_key(mo, pk);
	keys_phrase_words(pk, words[0]);
	keys_phrase_key(mr, pk);
	keys_phrase_words(pk, words[1]);
	explicit_bzero(pk, sizeof(pk));

	at("pwwra", pf, sizeof(pf));
	at("pwwrb", nf, sizeof(nf));
	puts_to(pf, "marco banana12\n", 0600);
	puts_to(nf, "marcob cherry12\n", 0600);
	at("fill", fill, sizeof(fill));
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_SWMDATA", smnt, 1);
	(void)setenv("SWM_STORE", store, 1);
	(void)setenv("SWM_FILL", fill, 1);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	av[0] = swmtool;
	av[1] = (char *)"place";
	av[2] = w_world;
	av[3] = (char *)"--phrase";
	av[4] = (char *)"--world-file";
	av[5] = wfr;
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = w_new;
	av[9] = nf;
	av[10] = w_esp;
	av[11] = p;
	av[12] = (char *)"/dev/null";
	av[13] = (char *)"backups";
	av[14] = (char *)users[0];
	av[15] = NULL;
	tl.b = b;
	tl.argv = av;
	tl.typed = typed;
	tl.ntyped = 1;
	tl.shown = 1;		/* the phrase */
	/* Another world's master on this box: refused, nothing written. */
	typed[0] = words[1];
	h0 = dev_hash(p);
	rc = ok ? tty_passwords(&tl) : -1;
	ok = ok && rc == 1 && strstr(tl.err, "another world on this box "
	    "holds world's keys") != NULL && dev_hash(p) == h0 &&
	    h0 != 0 && conf_images_in(oconf, store, 1);
	if (!ok)
		printf("\n    refusal: exit %d; stdout:\n%s    stderr:\n%s", rc,
		    tl.out, tl.err);
	/*
	 * The dead box's world, cut off before keys.wrap: the install's
	 * still, the journal and what it made there (the world's kernel
	 * store among it) for the reclaim.  Then cut off past keys.wrap,
	 * the reclaim's first: the world's, the install's blobs left, the
	 * journal there.  Then run again, the reclaim's: its own already,
	 * each image said.
	 */
	av[5] = wfo;
	typed[0] = words[0];
	(void)snprintf(ad, sizeof(ad), "%s/%s", store, PROVISION_ADDING);
	ok = ok && keys_blob_name(mo, KEYS_BLOB_KERNELS, NULL, kn) == 0 &&
	    snprintf(ks, sizeof(ks), "%s/%s", store, kn) > 0;
	(void)setenv("SWM_CRASH", "before", 1);
	rc = ok ? tty_passwords(&tl) : -1;
	ok = ok && rc == 9 && access(ad, F_OK) == 0 && access(ks, F_OK) == 0 &&
	    mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	ok = ok && unwrap(esp, users[0], passes[0], got) == 0 &&
	    memcmp(got, mn, sizeof(got)) == 0;
	(void)umount(esp);
	/* The approvals sealed again under the world's, the install's kept. */
	ok = ok && approvals_under(gfd, mo, &gr.id, &gnr.id) &&
	    approvals_under(gfd, mn, &gr.id, &gnr.id) &&
	    faccessat(gfd, gn[2], F_OK, AT_SYMLINK_NOFOLLOW) == 0;
	(void)setenv("SWM_CRASH", "after", 1);
	rc = ok ? tty_passwords(&tl) : -1;
	(void)unsetenv("SWM_CRASH");
	ok = ok && rc == 9 && access(ad, F_OK) == 0 &&
	    mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	ok = ok && unwrap(esp, users[0], passes[0], got) == 0 &&
	    memcmp(got, mo, sizeof(got)) == 0 && open_blob(esp, mn,
	    KEYS_BLOB_CONFIG, users[0], cb, sizeof(cb)) > 0;
	(void)umount(esp);
	/* Past the commit: the install's records stay for the reclaim. */
	ok = ok && approvals_under(gfd, mo, &gr.id, &gnr.id) &&
	    approvals_under(gfd, mn, &gr.id, &gnr.id) &&
	    faccessat(gfd, gn[2], F_OK, AT_SYMLINK_NOFOLLOW) == 0;
	if (!ok)
		printf("\n    cut off: exit %d; stdout:\n%s    stderr:\n%s", rc,
		    tl.out, tl.err);
	rc = ok ? tty_passwords(&tl) : -1;
	ok = ok && rc == 0 && strstr(tl.out, "place world: world already "
	    "this box's.  Images") != NULL &&
	    strstr(tl.out, "--session ") != NULL;
	if (!ok)
		printf("\n    restore: exit %d; stdout:\n%s    stderr:\n%s", rc,
		    tl.out, tl.err);
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	ok = ok && unwrap(esp, users[0], passes[0], got) == 0 &&
	    memcmp(got, mo, sizeof(got)) == 0 && unwrap(esp, users[1],
	    passes[1], got) == 0 && memcmp(got, mo, sizeof(got)) == 0 &&
	    unwrap(esp, users[2], passes[2], got) == 0 && memcmp(got, mr,
	    sizeof(got)) == 0;
	ok = ok && (n = open_blob(esp, mo, KEYS_BLOB_CONFIG, users[1], cb,
	    sizeof(cb))) > 0 && keys_config_parse(cb, (size_t)n, &cfg) == 0 &&
	    cfg.len[KEYS_CONFIG_CONF] == strlen(conf) &&
	    memcmp(cfg.f[KEYS_CONFIG_CONF], conf, strlen(conf)) == 0 &&
	    cfg.len[KEYS_CONFIG_HOST] == 7 &&
	    memcmp(cfg.f[KEYS_CONFIG_HOST], "deadbox", 7) == 0 &&
	    open_blob(esp, mo, KEYS_BLOB_HOME, NULL, hb, sizeof(hb)) ==
	    KEYS_HOME_KEY_LEN && memcmp(hb, hk, sizeof(hk)) == 0 &&
	    open_blob(esp, mo, KEYS_BLOB_DISK, NULL, db, sizeof(db)) ==
	    KEYS_DISK_KEY_LEN && memcmp(db, disk, sizeof(disk)) == 0 &&
	    open_blob(esp, mn, KEYS_BLOB_CONFIG, users[0], cb, sizeof(cb)) <
	    0 && open_blob(esp, mn, KEYS_BLOB_DISK, NULL, db, sizeof(db)) < 0;
	(void)umount(esp);
	memset(&rec, 0, sizeof(rec));
	ok = ok && (n = open_blob(store, mo, KEYS_BLOB_PLACE, NULL, rb,
	    sizeof(rb))) > 0 && keys_place_rec_parse(rb, (size_t)n, &rec) ==
	    0 && rec.kind == KEYS_PLACE_NONE && rec.settings.speed == 3 &&
	    rec.settings.tap == KEYS_SET_ON && rec.wifi[0].ssid_len == 4 &&
	    memcmp(rec.wifi[0].ssid, "home", 4) == 0 &&
	    strcmp(rec.wifi[0].pass, "wifipass") == 0;
	(void)snprintf(p, sizeof(p), "%s/%s", store, PROVISION_ADDING);
	ok = ok && conf_images_in(conf, store, 1) &&
	    conf_images_in(oconf, store, 0) && access(p, F_OK) != 0;
	/*
	 * This box's approvals, the world's now, as they were; the
	 * install's records and note gone; rescue's record stays.
	 */
	memset(&grd, 0, sizeof(grd));
	memset(&gnd, 0, sizeof(gnd));
	ok = ok && gpu_rom_rec_read(gfd, mo, &gr.id, &grd) == 0 &&
	    grd.src == gr.src && grd.len == gr.len &&
	    grd.watched == gr.watched && grd.when == gr.when &&
	    grd.how == gr.how && memcmp(grd.sha, gr.sha, sizeof(gr.sha)) ==
	    0 && gpu_nic_rec_read(gfd, mo, &gnr.id, &gnd) == 0 &&
	    gnd.group == gnr.group && gnd.when == gnr.when &&
	    gnd.how == gnr.how && memcmp(gnd.kernel, gnr.kernel,
	    sizeof(gnr.kernel)) == 0 && memcmp(gnd.box, gnr.box,
	    sizeof(gnr.box)) == 0 &&
	    faccessat(gfd, gn[0], F_OK, AT_SYMLINK_NOFOLLOW) != 0 &&
	    faccessat(gfd, gn[1], F_OK, AT_SYMLINK_NOFOLLOW) != 0 &&
	    faccessat(gfd, gn[2], F_OK, AT_SYMLINK_NOFOLLOW) != 0 &&
	    faccessat(gfd, gn[3], F_OK, AT_SYMLINK_NOFOLLOW) == 0;
	if (!ok)
		printf("\n    GPU records: wrong after the reclaim\n");
	/* Its VM kernels, rescue's laid under its master; the install's gone. */
	at("rel/" APPLIANCE_KERNELS_NAME "/index", p, sizeof(p));
	ix = slurp(p, &ixlen);
	ok = ok && ix != NULL && kernels_laid(store, mo, ix, ixlen) &&
	    keys_blob_name(mn, KEYS_BLOB_KERNELS, NULL, kn) == 0 &&
	    snprintf(p, sizeof(p), "%s/%s", store, kn) > 0 &&
	    access(p, F_OK) != 0;
	free(ix);
	/* Again: its own already, nothing written. */
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	h0 = dev_hash(p);
	rc = ok ? tty_passwords(&tl) : -1;
	ok = ok && rc == 0 && strstr(tl.out, "world already this box's") !=
	    NULL && dev_hash(p) == h0;
	if (!ok)
		printf("\n    again: exit %d; stdout:\n%s    stderr:\n%s", rc,
		    tl.out, tl.err);
	(void)unsetenv("SWM_EFI");
	(void)unsetenv("SWM_SWMDATA");
	(void)unsetenv("SWM_STORE");
	(void)unsetenv("SWM_FILL");
	if (gfd >= 0)
		(void)close(gfd);
	if (mounted)
		dom0_umount(smnt, &dcs);
	loop_free(dev);
	explicit_bzero(&st, sizeof(st));
	explicit_bzero(&rec, sizeof(rec));
	explicit_bzero(&cfg, sizeof(cfg));
	explicit_bzero(cb, sizeof(cb));
	explicit_bzero(rb, sizeof(rb));
	explicit_bzero(words, sizeof(words));
	explicit_bzero(mn, sizeof(mn));
	explicit_bzero(mo, sizeof(mo));
	explicit_bzero(mr, sizeof(mr));
	explicit_bzero(got, sizeof(got));
	explicit_bzero(hk, sizeof(hk));
	explicit_bzero(hb, sizeof(hb));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(db, sizeof(db));
	if (ok && no_mappers())
		PASS();
	else
		FAILM("the world is not the dead box's, or a refusal wrote");
}

/* ---- byol: a root's header back from its stripped copy ------------- */

/*
 * An /etc at dir/<name> for preboot passwd's login: marco's and root's
 * passwd, group and shadow lines, and the host's login.defs, ld.so.cache
 * and nsswitch.conf, what chpasswd and ld.so read.  Its path into etc;
 * 0, or -1.
 */
static int
etc_fake(const char *name, char *etc, size_t cap)
{
	char	p[700], cmd[1024];

	at(name, etc, cap);
	if (mkdir(etc, 0755) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/passwd", etc);
	puts_to(p, "root:x:0:0::/root:/bin/sh\n"
	    "marco:x:1000:1000::/home/user:/bin/sh\n", 0644);
	(void)snprintf(p, sizeof(p), "%s/group", etc);
	puts_to(p, "root:x:0:\nmarco:x:1000:\n", 0644);
	(void)snprintf(p, sizeof(p), "%s/shadow", etc);
	puts_to(p, "root:!:20000::::::\nmarco:!:20000::::::\n", 0600);
	(void)snprintf(cmd, sizeof(cmd), "for f in login.defs ld.so.cache "
	    "nsswitch.conf; do [ ! -f /etc/$f ] || cp /etc/$f '%s'/ || "
	    "exit 1; done", etc);
	return (system(cmd) == 0 ? 0 : -1);
}

/* Does etc's shadow give marco a SHA512 hash of pass? */
static int
shadow_takes(const char *etc, const char *pass)
{
	static const char	 who[] = "\nmarco:";
	char			 p[700], *sh, *h, *e, *c;
	size_t			 len;
	int			 ok = 0;

	(void)snprintf(p, sizeof(p), "%s/shadow", etc);
	if ((sh = (char *)slurp(p, &len)) == NULL)
		return (0);
	if ((h = memmem(sh, len, who, sizeof(who) - 1)) != NULL)
		h += sizeof(who) - 1;
	if (h != NULL && (e = memchr(h, ':', len - (size_t)(h - sh))) !=
	    NULL) {
		*e = '\0';
		ok = strncmp(h, "$6$", 3) == 0 && (c = crypt(pass, h)) !=
		    NULL && strcmp(c, h) == 0;
	}
	free(sh);
	return (ok);
}

/*
 * byol's root header lost and put back from its copy (swmtool.8, preboot
 * passwd): a LUKS2 root, preboot make's disk key a keyslot of it; the
 * copy, made by the recipe, holds that keyslot alone; the header zeroed,
 * the root is no LUKS; restored, the old password does not open it;
 * preboot passwd, in a namespace where etc_fake's is /etc (chpasswd
 * never writes the host's), opens it by the disk key and gives it the new
 * password's keyslot again; the login and keys.wrap take the new one.
 */
static void
byol_header_legs(void)
{
	static const char	 old[] = "banana12", nw[] = "cherry12";
	uint8_t			 m[KEYS_MASTER_LEN];
	char			 dev[64], esp[600], kd[700], hdr[600];
	char			 etc[600], lg[600], st[600], cmd[8192];
	int			 ok, ws = -1;

	TEST("byol: a root's header back from its stripped copy; preboot "
	    "passwd gives the password its keyslot again");
	if (loop_disk("dbh.img", 512, dev, sizeof(dev)) != 0) {
		FAILM("no loop disk");
		return;
	}
	at("bhesp", esp, sizeof(esp));
	at("bh.hdr", hdr, sizeof(hdr));
	at("lbh", lg, sizeof(lg));
	(void)snprintf(kd, sizeof(kd), "%s/" KEYS_BYOL_DIR, esp);
	ok = mkdir(esp, 0700) == 0 && etc_fake("bhetc", etc, sizeof(etc)) ==
	    0;
	/*
	 * The root, byol's: the store on the LUKS2 (swmtool store make, the
	 * install's), its root image mapped; preboot make reads the disk key
	 * from that mapping, a keyslot of the LUKS2 then, and keys.wrap.  The
	 * store closed after, the LUKS2 too.
	 */
	at("bhst", st, sizeof(st));
	(void)snprintf(cmd, sizeof(cmd), "{ mkdir -p '%s' && printf %%s '%s' | "
	    "cryptsetup luksFormat --type luks2 --batch-mode --pbkdf pbkdf2 "
	    "--pbkdf-force-iterations 1000 --key-file - '%s' && printf %%s "
	    "'%s' | cryptsetup open --key-file - '%s' dbh && '%s' store make "
	    "/dev/mapper/dbh dbh '%s' \"$(cat /proc/sys/kernel/random/uuid)\" "
	    "&& printf '%%s\\n' '%s' | '%s' preboot make '%s' marco '%s' us; "
	    "r=$?; '%s' store close dbh '%s'; cryptsetup close dbh; "
	    "exit $r; } >'%s' 2>&1", st, old, dev, old, dev, swmtool, st, old,
	    swmtool, esp, dev, swmtool, st, lg);
	if (ok && system(cmd) != 0) {
		show_log("lbh");
		ok = 0;
	}
	/* The recipe: the copy, the password's keyslot removed, one left. */
	(void)snprintf(cmd, sizeof(cmd), "{ umask 077 && cryptsetup "
	    "luksHeaderBackup '%s' --header-backup-file '%s' && "
	    "printf %%s '%s' | cryptsetup luksRemoveKey --key-file - '%s' "
	    "&& [ \"$(cryptsetup luksDump '%s' | grep -c '^  [0-9]*: "
	    "luks2')\" = 1 ]; } >/dev/null 2>&1", dev, hdr, old, hdr, hdr);
	ok = ok && system(cmd) == 0;
	/* The header zeroed: no LUKS.  Restored: the old password refused. */
	(void)snprintf(cmd, sizeof(cmd), "{ dd if=/dev/zero of='%s' bs=1M "
	    "count=16 conv=notrunc,fsync status=none && ! cryptsetup isLuks "
	    "'%s' && cryptsetup luksHeaderRestore --batch-mode '%s' "
	    "--header-backup-file '%s' && ! printf %%s '%s' | cryptsetup "
	    "open --test-passphrase --key-file - '%s'; } >/dev/null 2>&1",
	    dev, dev, dev, hdr, old, dev);
	ok = ok && system(cmd) == 0;
	/* preboot passwd: the password now, the new one twice. */
	(void)snprintf(cmd, sizeof(cmd), "printf '%%s\\n' '%s' '%s' '%s' | "
	    "'%s' preboot passwd --esp '%s' --luks '%s' marco >'%s' 2>&1",
	    old, nw, nw, swmtool, esp, dev, lg);
	ok = ok && (ws = ns_sh(cmd, etc, "/etc", NULL, MS_BIND, NULL)) !=
	    -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 0 &&
	    logged("lbh", "disk takes new password again") &&
	    logged("lbh", "login, disk and boot") &&
	    !logged_quiet("lbh", old) && !logged_quiet("lbh", nw);
	if (!ok && ws != -1)
		printf("\n    preboot passwd: wait status %#x\n", ws);
	/* The disk, keys.wrap and the login take the new password. */
	(void)snprintf(cmd, sizeof(cmd), "printf %%s '%s' | cryptsetup open "
	    "--test-passphrase --key-file - '%s' >/dev/null 2>&1", nw, dev);
	ok = ok && system(cmd) == 0 && unwrap(kd, "marco", nw, m) == 0 &&
	    unwrap(kd, KEYS_RESCUE_USER, nw, m) == 0 && shadow_takes(etc, nw);
	loop_free(dev);
	explicit_bzero(m, sizeof(m));
	if (ok)
		PASS();
	else
		FAILM("the root does not open, or the password has no keyslot");
}

/* ---- swmtool share: new, leave, on an install with no share -------- */

/* Three A/B worlds, work, ab and lab, none sharing; rescue, the decoy. */
#define SW_EXTRA	EXTRA_DEFAULT "world[work] = ab\n" \
			"world_users[work] = ann,annb\nworld[lab] = ab\n" \
			"world_users[lab] = lee,leeb\nswap = none\n" \
			"world_share[work] = no\nworld_share[lab] = no\n"
#define SW_SLOTS	8
#define SW_WORLDS	5
static const char *const	sw_user[SW_SLOTS] = { "ann", "annb", "lee",
    "leeb", "marco", "marcob", "rescue", "decoy" };
static const char *const	sw_pass[SW_SLOTS] = { "apple123", "grape123",
    "melon123", "lemon123", "banana12", "cherry12", "rescue12", "decoy123" };
/* Each slot's world, in the answer's order (work, lab given first). */
static const int		sw_world[SW_SLOTS] = { 0, 0, 1, 1, 2, 2, 3, 4 };

/* What the ESP and the store hold: each slot's config, each world's blob. */
struct sw_snap {
	uint8_t	cfg[SW_SLOTS][KEYS_CONFIG_MAX];
	ssize_t	clen[SW_SLOTS];
	uint8_t	raw[SW_WORLDS][512];
	size_t	rlen[SW_WORLDS];
	uint8_t	pt[SW_WORLDS][KEYS_SHARE_BLOB_LEN];
	ssize_t	ptlen[SW_WORLDS];
};

/* s of the ESP espdev (mounted at esp for the call) and the store.  0, -1. */
static int
sw_snap(const char *espdev, const char *esp, const char *store,
    struct sw_snap *s)
{
	uint8_t	 m[KEYS_MASTER_LEN], *b;
	char	 name[KEYS_BLOB_NAME_LEN + 1], p[700];
	size_t	 i, w;
	int	 rc = 0;

	memset(s, 0, sizeof(*s));
	if (mount(espdev, esp, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	for (i = 0; i < SW_SLOTS; i++) {
		w = (size_t)sw_world[i];
		if (unwrap(esp, sw_user[i], sw_pass[i], m) != 0 ||
		    (s->clen[i] = open_blob(esp, m, KEYS_BLOB_CONFIG,
		    sw_user[i], s->cfg[i], sizeof(s->cfg[i]))) <= 0 ||
		    keys_blob_name(m, KEYS_BLOB_SHARE, NULL, name) != 0) {
			rc = -1;
			break;
		}
		(void)snprintf(p, sizeof(p), "%s/%s", store, name);
		if ((b = slurp(p, &s->rlen[w])) == NULL ||
		    s->rlen[w] > sizeof(s->raw[w]))
			rc = -1;
		else
			memcpy(s->raw[w], b, s->rlen[w]);
		free(b);
		s->ptlen[w] = open_blob(store, m, KEYS_BLOB_SHARE, NULL,
		    s->pt[w], sizeof(s->pt[w]));
	}
	explicit_bzero(m, sizeof(m));
	if (umount(esp) != 0)
		rc = -1;
	return (rc);
}

/*
 * Is is the config was with the share's lines put in -- share_dir and
 * share_gid when withdir, session_share[sess] = 1 when sess is not NULL
 * (and any other session_share at 0, a part's) -- and nothing else
 * changed?
 */
static int
sw_same(const uint8_t *was, ssize_t wlen, const uint8_t *is, ssize_t ilen,
    const char *sess, size_t withdir)
{
	static const char	 dirs[] = "share_dir\t\t= /share\n"
	    "share_gid\t\t= 510000\n";
	struct keys_config	 c;
	char			 conf[KEYS_CONFIG_CONF_MAX + 1], want[64];
	char			 kept[KEYS_CONFIG_CONF_MAX + 1], *l, *e;
	uint8_t			 out[KEYS_CONFIG_MAX];
	size_t			 n = 0, k, on;

	if (wlen <= 0 || ilen <= 0 || keys_config_parse(is, (size_t)ilen,
	    &c) != 0 || c.len[KEYS_CONFIG_CONF] >= sizeof(conf))
		return (0);
	memcpy(conf, c.f[KEYS_CONFIG_CONF], c.len[KEYS_CONFIG_CONF]);
	conf[c.len[KEYS_CONFIG_CONF]] = '\0';
	(void)snprintf(want, sizeof(want), "session_share[%s]\t= 1\n",
	    sess != NULL ? sess : "");
	if (count_of(conf, dirs) != withdir || count_of(conf, "share_dir") !=
	    withdir || (sess != NULL && count_of(conf, want) != 1))
		return (0);
	for (l = conf, on = 0; *l != '\0'; l = e) {
		e = l + strcspn(l, "\n");
		e += *e == '\n';
		if (strncmp(l, "session_share[", 14) == 0) {
			on += strncmp(e - 5, "\t= 1\n", 5) == 0;
			continue;
		}
		if (strncmp(l, "share_dir", 9) == 0 ||
		    strncmp(l, "share_gid", 9) == 0)
			continue;
		k = (size_t)(e - l);
		memcpy(kept + n, l, k);
		n += k;
	}
	if (on != (sess != NULL))
		return (0);
	c.f[KEYS_CONFIG_CONF] = (uint8_t *)kept;
	c.len[KEYS_CONFIG_CONF] = n;
	k = keys_config_build(&c, out, sizeof(out));
	return (k == (size_t)wlen && memcmp(out, was, k) == 0);
}

/* Are slot i's config and its world's blob in a and b one, byte for byte? */
static int
sw_kept(const struct sw_snap *a, const struct sw_snap *b, size_t i)
{
	size_t	w = (size_t)sw_world[i];

	return (a->clen[i] == b->clen[i] && a->clen[i] > 0 &&
	    memcmp(a->cfg[i], b->cfg[i], (size_t)a->clen[i]) == 0 &&
	    a->rlen[w] == b->rlen[w] && memcmp(a->raw[w], b->raw[w],
	    a->rlen[w]) == 0);
}

/* Does the world's blob in s open, one size, to none (0) or a share (1)? */
static int
sw_shares(const struct sw_snap *s, size_t w)
{
	static const uint8_t	none[KEYS_SHARE_BLOB_LEN];

	if (s->ptlen[w] != KEYS_SHARE_BLOB_LEN || s->rlen[w] != s->rlen[0])
		return (-1);
	return (memcmp(s->pt[w], none, sizeof(none)) != 0);
}

/*
 * swmtool share --esp espdev --passwords dir/pwsw (lines) with words,
 * its output to dir/<log>; its exit status.
 */
static int
sw_run(const char *log, const char *espdev, const char *lines,
    const char *w0, const char *w1, const char *w2)
{
	char	 pf[600], *av[10];
	int	 n = 0;

	at("pwsw", pf, sizeof(pf));
	puts_to(pf, lines, 0600);
	av[n++] = swmtool;
	av[n++] = (char *)"share";
	av[n++] = w_esp;
	av[n++] = (char *)espdev;
	av[n++] = w_passwords;
	av[n++] = pf;
	av[n++] = (char *)w0;
	av[n++] = (char *)w1;
	if (w2 != NULL)
		av[n++] = (char *)w2;
	av[n] = NULL;
	return (run_log(log, NULL, NULL, av));
}

/* A refusal: exit 1, said, the ESP's bytes and every blob and config kept. */
static int
sw_refused(const char *log, const char *espdev, const char *esp,
    const char *store, const struct sw_snap *was, const char *lines,
    const char *w0, const char *w1, const char *w2, const char *why)
{
	static struct sw_snap	 is;
	uint64_t		 h = dev_hash(espdev);
	size_t			 i;
	int			 ok;

	ok = sw_run(log, espdev, lines, w0, w1, w2) == 1 &&
	    logged(log, why) && dev_hash(espdev) == h && h != 0 &&
	    sw_snap(espdev, esp, store, &is) == 0 && no_mappers();
	for (i = 0; ok && i < SW_SLOTS; i++)
		ok = sw_kept(was, &is, i);
	return (ok);
}

/*
 * As root: three A/B worlds and no share on a loop disk.  share join work
 * work, the first: work's own share made, its blob a key and label, the
 * image there (root's, the group's, 3770), its slots' configs the share's
 * lines and work's in it more, every other byte kept; every other world's
 * blob and configs as they were; the ESP and the store one time.  join ab
 * ab: ab's own, another key and label (no world holds another's).  part
 * ab ab: ab's configs as before but the share's dir and group, its blob
 * and its image kept (no data is deleted).  A join naming no session of a
 * world with no share makes nothing.  Refused, all kept: the decoy,
 * rescue, a session in it already, one not in it, no such session, two
 * worlds' slots, a wrong password, a line of another username; no
 * session named, new or leave, a usage.
 */
static void
share_wizard_legs(void)
{
	static struct sw_snap	 s0, s1, s2, s3, s4;
	uint8_t			 m[KEYS_MASTER_LEN], disk[KEYS_DISK_KEY_LEN];
	struct dmcrypt		 dcs, dci;
	struct timespec		 t;
	struct stat		 sb;
	char			 dev[64], p[600], esp[600], efi[600];
	char			 smnt[256], store[300], mnt2[256], pw[512];
	char			 img[700] = "";
	char			 img2[700] = "", bpath[700];
	char			 label2[KEYS_BLOB_NAME_LEN + 1];
	char			 label[2 * APPLIANCE_LABEL_BYTES + 1];
	size_t			 i, pl = 0;
	int			 ok, ni, up = 0;

	TEST("swmtool share join: work's own, its share made, its blob alone");
	for (i = 0; i < SW_SLOTS; i++)
		pl += (size_t)snprintf(pw + pl, sizeof(pw) - pl, "%s %s\n",
		    sw_user[i], sw_pass[i]);
	at("pwswi", p, sizeof(p));
	put(p, pw, pl, 0600);
	if (loop_disk("dsw.img", 512, dev, sizeof(dev)) != 0) {
		FAILM("no loop disk");
		return;
	}
	answer_at("sw.conf", "us", dev, "UTC", REPO, SW_EXTRA);
	at("espsw", esp, sizeof(esp));
	at("efisw", efi, sizeof(efi));
	(void)mkdir(esp, 0700);
	(void)mkdir(efi, 0700);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	ok = install("sw.conf", "pwswi", "rel", "fill", "lswi", 0) == 0 &&
	    mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	ok = ok && unwrap(esp, "marco", "banana12", m) == 0 &&
	    open_blob(esp, m, KEYS_BLOB_DISK, NULL, disk, sizeof(disk)) ==
	    KEYS_DISK_KEY_LEN;
	(void)umount(esp);
	(void)snprintf(p, sizeof(p), "%sp2", dev);
	up = ok = ok && dom0_mount(p, disk, "swmsw", &dcs, smnt,
	    sizeof(smnt)) == 0;
	(void)snprintf(store, sizeof(store), "%s/images", smnt);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_STORE", store, 1);
	ok = ok && sw_snap(p, esp, store, &s0) == 0;
	for (i = 0; ok && i < SW_WORLDS; i++)
		ok = sw_shares(&s0, i) == 0;
	ni = store_blobs_of(store, 2 * APPLIANCE_LABEL_BYTES, -1);
	ok = ok && sw_run("lsw0", p, "ann apple123\nannb grape123\n", "join",
	    "ann", "work") == 0 &&
	    logged("lsw0", "share: work in share at next boot; "
	    "data is kept") && !logged_quiet("lsw0", "annb") &&
	    /* Before anything here reads the store, and moves an atime. */
	    store_one_time(store) && sw_snap(p, esp, store, &s1) == 0 &&
	    store_blobs_of(store, 2 * APPLIANCE_LABEL_BYTES, -1) == ni + 1;
	/* work's: a key and label of its own, a share; the rest kept. */
	ok = ok && sw_shares(&s1, 0) == 1 &&
	    strnlen((char *)s1.pt[0] + KEYS_SHARE_KEY_LEN, sizeof(label)) ==
	    sizeof(label) - 1 && store_blobs(store) == SW_WORLDS;
	if (ok) {
		memcpy(label, s1.pt[0] + KEYS_SHARE_KEY_LEN, sizeof(label));
		ok = label_is_new(label);
	}
	for (i = 0; ok && i < SW_SLOTS; i++)
		ok = sw_world[i] == 0 ? sw_same(s0.cfg[i], s0.clen[i],
		    s1.cfg[i], s1.clen[i], "work", 1) : sw_kept(&s0, &s1, i);
	memset(&t, 0, sizeof(t));
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	if (ok) {
		ok = one_mtime(esp, &t, 0);
		(void)umount(esp);
	}
	ok = ok && no_mappers();
	if (ok) {
		(void)snprintf(img, sizeof(img), "%s/%s", store, label);
		ok = dom0_mount(img, s1.pt[0], "sharesw", &dci, mnt2,
		    sizeof(mnt2)) == 0;
		ok = ok && stat(mnt2, &sb) == 0 && sb.st_uid == 0 &&
		    sb.st_gid == APPLIANCE_SHARE_GID &&
		    (sb.st_mode & 07777) == 03770;
		if (ok)
			dom0_umount(mnt2, &dci);
	}
	/* The rewritten config parses as the compositor's do. */
	if (ok) {
		struct keys_config	c;
		char			cmd[1024], cf[KEYS_CONFIG_CONF_MAX + 1];

		ok = keys_config_parse(s1.cfg[0], (size_t)s1.clen[0], &c) == 0;
		if (ok) {
			memcpy(cf, c.f[KEYS_CONFIG_CONF],
			    c.len[KEYS_CONFIG_CONF]);
			cf[c.len[KEYS_CONFIG_CONF]] = '\0';
			at("conf.sw", mnt2, sizeof(mnt2));
			puts_to(mnt2, cf, 0600);
			(void)snprintf(cmd, sizeof(cmd), "'%s/conf_check' "
			    "'%s' 2>&1", bindir, mnt2);
			ok = system(cmd) == 0;
		}
	}
	if (ok)
		PASS();
	else
		FAILM("no share, its blobs or configs wrong, or a time moved");

	/* No world holds another's share. */
	TEST("swmtool share join: ab's own, another key and label");
	ok = ok && sw_run("lsw1", p, "marco banana12\nmarcob cherry12\n",
	    "join", "marco", "ab") == 0 && store_one_time(store) &&
	    sw_snap(p, esp, store, &s2) == 0 && sw_shares(&s2, 2) == 1 &&
	    memcmp(s2.pt[2], s1.pt[0], KEYS_SHARE_KEY_LEN) != 0 &&
	    memcmp(s2.pt[2] + KEYS_SHARE_KEY_LEN, s1.pt[0] +
	    KEYS_SHARE_KEY_LEN, KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN) !=
	    0 && store_blobs(store) == SW_WORLDS;
	for (i = 0; ok && i < SW_SLOTS; i++)
		ok = sw_world[i] == 2 ? sw_same(s0.cfg[i], s0.clen[i],
		    s2.cfg[i], s2.clen[i], "ab", 1) : sw_kept(&s1, &s2, i);
	/* ab's image, there and opened by its own key. */
	if (ok) {
		memcpy(label, s2.pt[2] + KEYS_SHARE_KEY_LEN, sizeof(label));
		(void)snprintf(img2, sizeof(img2), "%s/%s", store, label);
		ok = label_is_new(label) && dom0_mount(img2, s2.pt[2],
		    "sharesw2", &dci, mnt2, sizeof(mnt2)) == 0;
		if (ok)
			dom0_umount(mnt2, &dci);
	}
	if (ok)
		PASS();
	else
		FAILM("ab has no share of its own, or another world changed");

	/* No data is deleted. */
	TEST("swmtool share part: ab out; its share, blob and data kept");
	ok = ok && sw_run("lsw2", p, "marco banana12\nmarcob cherry12\n",
	    "part", "marco", "ab") == 0 &&
	    logged("lsw2", "share: ab out of share at next boot; "
	    "data is kept") && store_one_time(store) &&
	    sw_snap(p, esp, store, &s3) == 0 && sw_shares(&s3, 2) == 1 &&
	    memcmp(s3.pt[2], s2.pt[2], KEYS_SHARE_BLOB_LEN) == 0 &&
	    store_blobs(store) == SW_WORLDS;
	for (i = 0; ok && i < SW_SLOTS; i++)
		ok = sw_world[i] == 2 ? sw_same(s0.cfg[i], s0.clen[i],
		    s3.cfg[i], s3.clen[i], NULL, 1) : sw_kept(&s2, &s3, i);
	ok = ok && stat(img2, &sb) == 0 && stat(img, &sb) == 0 &&
	    dom0_mount(img2, s3.pt[2], "sharesw3", &dci, mnt2,
	    sizeof(mnt2)) == 0;
	if (ok)
		dom0_umount(mnt2, &dci);
	if (ok)
		PASS();
	else
		FAILM("ab did not part, or its share or another world changed");

	/*
	 * A join naming no session of lab, which has no share: refused
	 * before anything is made.  Then a world laid before share blobs,
	 * lab with its blob gone: read as no share, as the monitor reads it,
	 * so a join makes its share.
	 */
	TEST("swmtool share join: none made for no session; no blob, none");
	ni = store_blobs_of(store, 2 * APPLIANCE_LABEL_BYTES, -1);
	ok = ok && sw_refused("lsw2r", p, esp, store, &s3, "lee melon123\n"
	    "leeb lemon123\n", "join", "lee", "nosuch",
	    "share: nosuch: no session of world") &&
	    store_blobs_of(store, 2 * APPLIANCE_LABEL_BYTES, -1) == ni &&
	    store_blobs(store) == SW_WORLDS;
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	if (ok) {
		ok = unwrap(esp, "lee", "melon123", m) == 0 &&
		    keys_blob_name(m, KEYS_BLOB_SHARE, NULL, label2) == 0;
		explicit_bzero(m, sizeof(m));
		(void)umount(esp);
	}
	(void)snprintf(bpath, sizeof(bpath), "%s/%s", store, label2);
	ok = ok && unlink(bpath) == 0 && sw_run("lsw2n", p, "lee melon123\n"
	    "leeb lemon123\n", "join", "lee", "lab") == 0 &&
	    lstat(bpath, &sb) == 0;
	ok = ok && store_one_time(store) && sw_snap(p, esp, store, &s4) == 0 &&
	    sw_shares(&s4, 1) == 1;
	if (ok)
		PASS();
	else
		FAILM("a join made a share for no session, or one with no blob "
		    "was refused");

	TEST("swmtool share refused: decoy, rescue, in, out, none, wrong");
	ok = ok && sw_refused("lsw3", p, esp, store, &s4, "decoy decoy123\n"
	    "rescue rescue12\n", "join", "decoy", "decoy",
	    "the two usernames open different worlds") &&
	    sw_refused("lsw4", p, esp, store, &s4, "rescue rescue12\n"
	    "decoy decoy123\n", "join", "rescue", "rescue",
	    "the two usernames open different worlds") &&
	    sw_refused("lsw5", p, esp, store, &s4, "ann apple123\n"
	    "annb grape123\n", "join", "ann", "work",
	    "share: work: in share already") &&
	    sw_refused("lsw6", p, esp, store, &s4, "marco banana12\n"
	    "marcob cherry12\n", "part", "marco", "ab",
	    "share: ab: not in share") &&
	    sw_refused("lsw7", p, esp, store, &s4, "lee melon123\n"
	    "marcob cherry12\n", "join", "lee", "lab",
	    "the two usernames open different worlds") &&
	    sw_refused("lsw8", p, esp, store, &s4, "marco banana13\n"
	    "marcob cherry12\n", "join", "marco", "ab",
	    "wrong username or password") &&
	    sw_refused("lsw9", p, esp, store, &s4, "ann apple123\n"
	    "marcob cherry12\n", "part", "marco", "ab",
	    "no \"username password\" line of the first login") &&
	    sw_run("lsw10", p, "", "join", "marco", NULL) == 2 &&
	    sw_run("lsw11", p, "", "new", "marco", NULL) == 2 &&
	    sw_run("lsw12", p, "", "leave", "marco", NULL) == 2 &&
	    sw_run("lsw13", p, "", "join", "marco", "Ab/") == 2;
	for (i = 3; ok && i <= 13; i++) {
		(void)snprintf(mnt2, sizeof(mnt2), "lsw%zu", i);
		ok = !logged_quiet(mnt2, "marcob") && !logged_quiet(mnt2,
		    "leeb") && !logged_quiet(mnt2, "annb");
	}
	if (ok)
		PASS();
	else
		FAILM("taken, a username said, or a blob or config moved");

	/*
	 * A part cut off between the slots, made by hand: ann's config (A)
	 * put back as it was with work in the share, annb's (B) out.  A part
	 * brings A to B and writes B as it was; then both out, a part is
	 * refused.
	 */
	TEST("swmtool share part: a slot left in by a part cut off, put out");
	{
		uint8_t		*sa = NULL, *sb0 = NULL, *sb1 = NULL;
		size_t		 sl = 0, sbl0 = 0, sbl1 = 0;
		char		 an[KEYS_BLOB_NAME_LEN + 1];
		char		 bn[KEYS_BLOB_NAME_LEN + 1], bp[700];

		ok = ok && mount(p, esp, "vfat", 0, NULL) == 0;
		if (ok) {
			ok = unwrap(esp, "ann", "apple123", m) == 0 &&
			    keys_blob_name(m, KEYS_BLOB_CONFIG, "ann", an) == 0;
			explicit_bzero(m, sizeof(m));
			(void)snprintf(bpath, sizeof(bpath), "%s/%s", esp, an);
			ok = ok && (sa = slurp(bpath, &sl)) != NULL;
			(void)umount(esp);
		}
		ok = ok && sw_run("lsw14", p, "ann apple123\nannb grape123\n",
		    "part", "ann", "work") == 0 &&
		    mount(p, esp, "vfat", 0, NULL) == 0;
		if (ok) {
			put(bpath, (char *)sa, sl, 0600);
			(void)umount(esp);
		}
		free(sa);
		/* B's raw blob, which the repair must not write. */
		ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
		if (ok) {
			ok = unwrap(esp, "annb", "grape123", m) == 0 &&
			    keys_blob_name(m, KEYS_BLOB_CONFIG, "annb", bn) ==
			    0;
			explicit_bzero(m, sizeof(m));
			(void)snprintf(bp, sizeof(bp), "%s/%s", esp, bn);
			ok = ok && (sb0 = slurp(bp, &sbl0)) != NULL;
			(void)umount(esp);
		}
		ok = ok && sw_snap(p, esp, store, &s3) == 0 &&
		    sw_same(s0.cfg[0], s0.clen[0], s3.cfg[0], s3.clen[0],
		    "work", 1) && sw_same(s0.cfg[1], s0.clen[1], s3.cfg[1],
		    s3.clen[1], NULL, 1) &&
		    sw_run("lsw15", p, "ann apple123\nannb grape123\n",
		    "part", "ann", "work") == 0;
		if (ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0) {
			sb1 = slurp(bp, &sbl1);
			(void)umount(esp);
		}
		ok = ok && sb1 != NULL && sbl1 == sbl0 &&
		    memcmp(sb0, sb1, sbl0) == 0;
		free(sb0);
		free(sb1);
		ok = ok &&
		    sw_snap(p, esp, store, &s3) == 0 &&
		    sw_same(s0.cfg[0], s0.clen[0], s3.cfg[0], s3.clen[0], NULL,
		    1) && sw_same(s0.cfg[1], s0.clen[1], s3.cfg[1], s3.clen[1],
		    NULL, 1) && sw_shares(&s3, 0) == 1 &&
		    sw_refused("lsw16", p, esp, store, &s3, "ann apple123\n"
		    "annb grape123\n", "part", "ann", "work",
		    "share: work: not in share");
	}
	if (ok)
		PASS();
	else
		FAILM("a slot left in the share was not put out, or B moved");
	(void)unsetenv("SWM_EFI");
	(void)unsetenv("SWM_STORE");
	if (up)
		dom0_umount(smnt, &dcs);
	loop_free(dev);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(&s0, sizeof(s0));
	explicit_bzero(&s1, sizeof(s1));
	explicit_bzero(&s2, sizeof(s2));
	explicit_bzero(&s3, sizeof(s3));
}

/*
 * As root: ab's VM sessions (VMS) laid down on a loop disk with no swap.
 * Each of ab's slots names its own image for each, not its root and not
 * the other slot's; each opens under ab's master, keys_data_key(master,
 * label), and holds its fill's mark: the session's name, ab's packages,
 * nohome.  Nothing is left mapped.
 */
/*
 * The firmware every install here lays (SWM_FIRMWARE, the test hook): one
 * record, written to dir/fw, its digest into fw_dg.
 */
static uint8_t	fw_dg[KEYS_CONFIG_FW_LEN];

static void
fw_fixture(void)
{
	static const uint8_t	data[] = "fixture\n";
	uint8_t			pt[128];
	size_t			len = 0, last = 0;
	char			p[600];

	if (keys_firmware_rec(pt, sizeof(pt), &len, &last,
	    "lib/firmware/fixture.fw", data, sizeof(data) - 1) != 0)
		errx(1, "fw_fixture");
	keys_firmware_digest(pt, len, fw_dg);
	at("fw", p, sizeof(p));
	put(p, (const char *)pt, len, 0644);
}

/*
 * The firmware digest user's config names (KEYS_CONFIG_FW) into dg, from
 * the ESP espdev mounted read-only at mnt: 1, 0 when it names none, -1.
 */
static int
fw_of(const char *espdev, const char *mnt, const char *user,
    const char *pass, uint8_t dg[KEYS_CONFIG_FW_LEN])
{
	struct keys_config	c;
	uint8_t			m[KEYS_MASTER_LEN], buf[8192];
	ssize_t			n;
	int			rc = -1;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if (unwrap(mnt, user, pass, m) == 0 &&
	    (n = open_blob(mnt, m, KEYS_BLOB_CONFIG, user, buf,
	    sizeof(buf))) > 0 && keys_config_parse(buf, (size_t)n, &c) == 0) {
		rc = c.len[KEYS_CONFIG_FW] == KEYS_CONFIG_FW_LEN;
		if (rc)
			memcpy(dg, c.f[KEYS_CONFIG_FW], KEYS_CONFIG_FW_LEN);
	}
	(void)umount(mnt);
	explicit_bzero(m, sizeof(m));
	return (rc);
}

/*
 * slot s's dom0.conf (users[s], passes[s]) into conf, its boot field into
 * boot, read from the ESP espdev mounted read-only at mnt.  0, or -1.
 */
static int
conf_as(const char *espdev, const char *mnt, const char *user,
    const char *pass, char *conf, size_t cap, uint8_t boot[KEYS_CONFIG_BOOT_LEN])
{
	struct keys_config	c;
	uint8_t			m[KEYS_MASTER_LEN], buf[8192];
	ssize_t			n;
	int			rc = -1;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if (unwrap(mnt, user, pass, m) == 0 &&
	    (n = open_blob(mnt, m, KEYS_BLOB_CONFIG, user, buf,
	    sizeof(buf))) > 0 && keys_config_parse(buf, (size_t)n, &c) == 0 &&
	    c.len[KEYS_CONFIG_CONF] < cap) {
		memcpy(conf, c.f[KEYS_CONFIG_CONF], c.len[KEYS_CONFIG_CONF]);
		conf[c.len[KEYS_CONFIG_CONF]] = '\0';
		memcpy(boot, c.f[KEYS_CONFIG_BOOT], KEYS_CONFIG_BOOT_LEN);
		rc = 0;
	}
	(void)umount(mnt);
	explicit_bzero(m, sizeof(m));
	return (rc);
}

/*
 * The label of user's world's own share, from its blob in store, the ESP
 * espdev mounted at mnt for the call.  0, or -1: no share, or no blob.
 */
static int
share_label_as(const char *espdev, const char *mnt, const char *store,
    const char *user, const char *pass, char *label, size_t cap)
{
	static const uint8_t	none[KEYS_SHARE_BLOB_LEN];
	uint8_t			m[KEYS_MASTER_LEN], pt[KEYS_SHARE_BLOB_LEN];
	int			rc = -1;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if (unwrap(mnt, user, pass, m) == 0 && open_blob(store, m,
	    KEYS_BLOB_SHARE, NULL, pt, sizeof(pt)) == KEYS_SHARE_BLOB_LEN &&
	    memcmp(pt, none, sizeof(pt)) != 0 && snprintf(label, cap, "%.*s",
	    (int)(KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN),
	    (char *)pt + KEYS_SHARE_KEY_LEN) > 0 && label_is_new(label))
		rc = 0;
	(void)umount(mnt);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(pt, sizeof(pt));
	return (rc);
}

/* Slot s's dom0.conf and boot field, conf_as with the answer's own. */
static int
conf_of(const char *espdev, const char *mnt, int s, char *conf, size_t cap,
    uint8_t boot[KEYS_CONFIG_BOOT_LEN])
{
	return (conf_as(espdev, mnt, users[s], passes[s], conf, cap, boot));
}

/*
 * swmtool session, its answers from script on stdin, SWM_FILL the fill
 * stand-in: its exit, or -1.
 */
static int
script_run(const char *log, const char *script, const char *fill,
    char *const av[])
{
	char	p[600];
	int	fd, save, rc;

	at("sessin", p, sizeof(p));
	puts_to(p, script, 0600);
	if ((fd = open(p, O_RDONLY)) < 0 || (save = dup(STDIN_FILENO)) < 0)
		return (-1);
	(void)dup2(fd, STDIN_FILENO);
	(void)close(fd);
	rc = run_log(log, NULL, fill, av);
	(void)dup2(save, STDIN_FILENO);
	(void)close(save);
	return (rc);
}

static int
session_run(const char *log, const char *script, char *const av[])
{
	return (script_run(log, script, "fill", av));
}

/* How many slots keys.wrap on espdev holds, mounted at mnt; or -1. */
static int
slots_of(const char *espdev, const char *mnt)
{
	struct keys_wrap	 kw;
	char			 p[600];
	uint8_t			*buf;
	size_t			 len;
	int			 n = -1;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/%s", mnt, PROVISION_WRAP_NAME);
	if ((buf = slurp(p, &len)) != NULL && keys_deserialize(&kw, buf,
	    len) == 0)
		n = (int)kw.nslots;
	free(buf);
	(void)umount(mnt);
	return (n);
}

/* How many entries top holds, or -1; espdev's root mounted at it, if any. */
static int
entries(const char *top, const char *espdev)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if (espdev != NULL && mount(espdev, top, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if ((d = opendir(top)) == NULL)
		n = -1;
	while (d != NULL && (de = readdir(d)) != NULL)
		n += de->d_name[0] != '.';
	if (d != NULL)
		(void)closedir(d);
	if (espdev != NULL)
		(void)umount(top);
	return (n);
}

/* Does store hold an image of the label key[sel] names in conf? */
static int
in_store(const char *store, const char *conf, const char *key,
    const char *sel, char *lab, size_t cap)
{
	struct stat	sb;
	char		p[700];

	if (conf_label(conf, key, sel, lab, cap) != 0)
		return (0);
	(void)snprintf(p, sizeof(p), "%s/%s", store, lab);
	return (lstat(p, &sb) == 0 && S_ISREG(sb.st_mode));
}

/* name, a box of an Intel display GPU and a second GPU of vendor, as SWM_SYS. */
static void
gpu_sys(const char *name, const char *vendor)
{
	static const char *const	 fn[] = { "0000:00:02.0", "0000:01:00.0" };
	char				 d[500], p[600];
	int				 i;

	at(name, d, sizeof(d));
	(void)setenv("SWM_SYS", d, 1);
	for (i = 0; i < 2; i++) {
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", d, fn[i]);
		(void)mkdirs(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/class", d,
		    fn[i]);
		puts_to(p, "0x030000\n", 0644);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", d,
		    fn[i]);
		puts_to(p, i == 0 ? "0x8086\n" : vendor, 0644);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/device", d,
		    fn[i]);
		puts_to(p, "0x1234\n", 0644);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/boot_vga",
		    d, fn[i]);
		puts_to(p, i == 0 ? "1\n" : "0\n", 0644);
	}
}

/* One PCI function under the sysfs d, in IOMMU group grp. */
static void
dev_fn(const char *d, const char *addr, const char *cls, const char *vd,
    const char *dv, int grp)
{
	char	p[700], g[700];

	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", d, addr);
	(void)mkdirs(p, 0755);
	(void)snprintf(g, sizeof(g), "%s/kernel/iommu_groups/%d/devices", d,
	    grp);
	(void)mkdirs(g, 0755);
	(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/%d/devices/%s", d,
	    grp, addr);
	puts_to(p, "", 0644);
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/iommu_group", d,
	    addr);
	(void)snprintf(g, sizeof(g), "../../../kernel/iommu_groups/%d", grp);
	if (symlink(g, p) != 0)
		err(1, "symlink %s", p);
#define DEV_PUT(f, v) do { \
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/" f, d, addr); \
	puts_to(p, v, 0644); \
} while (0)
	DEV_PUT("class", cls);
	DEV_PUT("vendor", vd);
	DEV_PUT("device", dv);
	DEV_PUT("subsystem_vendor", "0x8086\n");
	DEV_PUT("subsystem_device", "0x0000\n");
	DEV_PUT("boot_vga", strcmp(cls, "0x030000\n") == 0 ? "1\n" : "0\n");
	/* A 512-byte image in a 64 KiB ROM BAR. */
	DEV_PUT("resource", "0x0 0x0 0x0\n0x0 0x0 0x0\n0x0 0x0 0x0\n"
	    "0x0 0x0 0x0\n0x0 0x0 0x0\n0x0 0x0 0x0\n"
	    "0x00000000fe000000 0x00000000fe00ffff 0x0000000000046200\n");
#undef DEV_PUT
	{
		uint8_t	rom[512];

		memset(rom, 0, sizeof(rom));
		rom[0] = 0x55;
		rom[1] = 0xaa;
		memcpy(rom + 2, addr, strlen(addr));
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/rom", d,
		    addr);
		put(p, rom, sizeof(rom), 0600);
	}
}

/*
 * name, a box of a display GPU, an excluded GPU (10de:1000) and NIC
 * 0000:59:00.0 (8086:15f3, the catch-all row, "none"), each with a ROM,
 * the NIC alone in group 12, or shared with a USB controller; its
 * identity, a product_uuid.  Its sysfs into d.
 */
static void
dev_sys(const char *name, int shared, char *d, size_t cap)
{
	char	p[700], cmd[800];

	at(name, d, cap);
	(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", d);
	(void)system(cmd);
	dev_fn(d, "0000:00:02.0", "0x030000\n", "0x8086\n", "0x9a49\n", 1);
	dev_fn(d, "0000:59:00.0", "0x020000\n", "0x8086\n", "0x15f3\n", 12);
	/* An NVIDIA before Turing: its row excluded, its ROM never asked. */
	dev_fn(d, "0000:01:00.0", "0x030200\n", "0x10de\n", "0x1000\n", 2);
	if (shared)
		dev_fn(d, "0000:5b:00.0", "0x0c0330\n", "0x1b21\n",
		    "0x1242\n", 12);
	(void)snprintf(p, sizeof(p), "%s/class/dmi/id", d);
	(void)mkdirs(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/class/dmi/id/product_uuid", d);
	puts_to(p, "12345678-90ab-4cde-8f01-23456789abcd\n", 0644);
}

/* appliance_approvals with its refusal's words kept off the screen. */
static int
caught_approvals(const struct install_answer *ans, const char *sys,
    const char *ks, struct appliance *app)
{
	int	o2, nul, rc;

	(void)fflush(stderr);
	o2 = dup(STDERR_FILENO);
	if ((nul = open("/dev/null", O_WRONLY | O_CLOEXEC)) >= 0) {
		(void)dup2(nul, STDERR_FILENO);
		(void)close(nul);
	}
	rc = appliance_approvals(ans, sys, ks, 1794355200, app);
	if (o2 >= 0) {
		(void)dup2(o2, STDERR_FILENO);
		(void)close(o2);
	}
	return (rc);
}

/*
 * name, a box of two network functions, as SWM_SYS: an RTL8111 with no ROM
 * image, which the install records, and a Wi-Fi card with one, which it
 * leaves to F9; behind an IOMMU (a group), as a dom0 must be.
 */
static void
nic_sys(const char *name)
{
	static const char *const	 fn[] = { "0000:02:00.0", "0000:03:00.0" };
	static const char *const	 cls[] = { "0x020000\n", "0x028000\n" };
	static const char *const	 vd[] = { "0x10ec\n", "0x168c\n" };
	static const char *const	 dv[] = { "0x8168\n", "0x0042\n" };
	char				 d[500], p[600];
	int				 i;

	at(name, d, sizeof(d));
	(void)setenv("SWM_SYS", d, 1);
	(void)snprintf(p, sizeof(p), "%s/kernel/iommu_groups/0", d);
	(void)mkdirs(p, 0755);
	for (i = 0; i < 2; i++) {
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s", d, fn[i]);
		(void)mkdirs(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/class", d,
		    fn[i]);
		puts_to(p, cls[i], 0644);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/vendor", d,
		    fn[i]);
		puts_to(p, vd[i], 0644);
		(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/device", d,
		    fn[i]);
		puts_to(p, dv[i], 0644);
		(void)snprintf(p, sizeof(p),
		    "%s/bus/pci/devices/%s/subsystem_vendor", d, fn[i]);
		puts_to(p, "0x1458\n", 0644);
		(void)snprintf(p, sizeof(p),
		    "%s/bus/pci/devices/%s/subsystem_device", d, fn[i]);
		puts_to(p, "0xe000\n", 0644);
	}
	(void)snprintf(p, sizeof(p), "%s/bus/pci/devices/%s/rom", d, fn[1]);
	puts_to(p, "", 0600);
}

/*
 * swmtool session's add, list, dump and a container's removal, on the
 * install session_change left: box, a container on workspace 6, and vm3,
 * a VM on 7, each one root its slots share filled in the jail (the
 * stand-in's mark), box a home of its own shared by both slots; list and
 * dump say them; box removed takes its two images, vm3's stay.
 */
static void
session_add_legs(char *espdev, const char *efi, const char *store,
    char *const sv[])
{
	char		 c[2][4096], r[2][2][64], h[2][64], p[700], *lv[8];
	char		 c0[4096], shp[2][64];
	uint8_t		 b[KEYS_CONFIG_BOOT_LEN];
	struct stat	 sb;
	struct timespec	 t;
	ssize_t		 n0;
	int		 ok, s, i;

	TEST("swmtool session add: a container and a VM, list, dump; the VM's "
	    "viewer, as the install makes it, in no session list");
	ok = session_run("lsa", "add\nbox\ncontainer\n6\n\n\n\n\n\n"
	    "add\nvm3\nvm\n7\n\n\n\nviewer\n\n\n\ndone\n", sv) == 0 &&
	    logged("lsa", "session: written") &&
	    logged("lsa", "Disposables for vm3? (viewer") &&
	    logged("lsa", "Program the viewer runs? [gvim -f] ") &&
	    !logged_quiet("lsa", "  viewer: vm");
	for (s = 0; ok && s < 2; s++)
		ok = conf_of(espdev, efi, s, c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "session_disposable[vm3]\t= viewer\n") !=
		    NULL && strstr(c[s], "session_disposable[box]") == NULL &&
		    strstr(c[s], "session_class[viewer]\t= disposable\n") !=
		    NULL && strstr(c[s], "program[viewer]\t= gvim -f\n") !=
		    NULL && strstr(c[s], "session_uid[viewer]") == NULL &&
		    in_store(store, c[s], "session_image", "viewer", shp[s],
		    sizeof(shp[s]));
	ok = ok && strcmp(shp[0], shp[1]) == 0;
	for (s = 0; ok && s < 2; s++)
		ok = conf_of(espdev, efi, s, c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "session_isolation[box]\t= container\n") !=
		    NULL && strstr(c[s], "session_uid[box]\t= 500004\n") !=
		    NULL && strstr(c[s], "workspace_session[6]\t= box\n") !=
		    NULL && strstr(c[s], "session_isolation[vm3]\t= vm\n") !=
		    NULL && strstr(c[s], "workspace_session[7]\t= vm3\n") !=
		    NULL && strstr(c[s], "session_daemon[vm3]\t= "
		    "/usr/local/bin/swm-vmm\n") != NULL &&
		    in_store(store, c[s], "session_image", "box", r[s][0],
		    sizeof(r[s][0])) && in_store(store, c[s], "session_image",
		    "vm3", r[s][1], sizeof(r[s][1])) && in_store(store, c[s],
		    "session_home", "box", h[s], sizeof(h[s]));
	ok = ok && strcmp(r[0][0], r[1][0]) == 0 &&
	    strcmp(r[0][1], r[1][1]) == 0 && strcmp(h[0], h[1]) == 0;
	t.tv_sec = 0;
	ok = ok && one_mtime(store, &t, 1);
	/* list and dump: they say, and write nothing. */
	for (i = 0; i < 4; i++)
		lv[i] = sv[i];
	lv[4] = sv[4];
	lv[5] = sv[5];
	lv[6] = (char *)"list";
	lv[7] = NULL;
	ok = ok && session_run("lsl", "", lv) == 0 &&
	    logged("lsl", "box: container") && logged("lsl", "vm3: vm") &&
	    logged("lsl", "workspaces 6") && !logged_quiet("lsl", "viewer:");
	lv[6] = (char *)"dump";
	ok = ok && session_run("lsd", "", lv) == 0 &&
	    logged("lsd", "--- slot A's dom0.conf") &&
	    logged("lsd", "session_isolation[box]");
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a session added is wrong, or list or dump");

	TEST("swmtool session: a container session removed, its images too");
	ok = ok && session_run("lsr", "box\nyes\ndone\n", sv) == 0;
	for (s = 0; ok && s < 2; s++) {
		ok = conf_of(espdev, efi, s, c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "[box]") == NULL &&
		    strstr(c[s], "= box\n") == NULL &&
		    strstr(c[s], "session_isolation[vm3]") != NULL;
		(void)snprintf(p, sizeof(p), "%s/%s", store, r[s][0]);
		ok = ok && lstat(p, &sb) != 0;
		(void)snprintf(p, sizeof(p), "%s/%s", store, r[s][1]);
		ok = ok && lstat(p, &sb) == 0;
	}
	(void)snprintf(p, sizeof(p), "%s/%s", store, h[0]);
	ok = ok && lstat(p, &sb) != 0;
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a container session removed left its lines or images");

	/*
	 * A question that gives nothing (the end of its input, as Ctrl-C
	 * gives: plan_gen.c) with the world's keys held, after an add made
	 * its root and home: the run goes out its own way, nothing written,
	 * the add's images gone.
	 */
	TEST("swmtool session: a question unanswered: exit 3, nothing "
	    "written, its images gone");
	n0 = entries_of(store);
	ok = conf_of(espdev, efi, 0, c0, sizeof(c0), b) == 0 && n0 >= 0 &&
	    session_run("lsx", "add\nbox9\ncontainer\n6\n\n\n\n\n", sv) ==
	    INSTALL_EXIT_UNWRITTEN &&
	    conf_of(espdev, efi, 0, c[0], sizeof(c[0]), b) == 0 &&
	    strcmp(c0, c[0]) == 0 && entries_of(store) == n0;
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a question unanswered wrote, or left the add's images");

	/*
	 * Ctrl-C at its next question, as a person on a terminal gives it,
	 * the world's keys held (provision_hold): the prompt takes it, the
	 * run goes out its own way, exit 3, nothing written, the add's
	 * images gone.
	 */
	TEST("swmtool session: Ctrl-C after an add, the keys held: exit 3, "
	    "nothing written, its images gone");
	{
		static const char *const	typed[] = { "add", "box9",
		    "container", "6", "", "", "", "", "", E2E_TTY_INTR };
		static struct tty_leg		tl;
		char				f[600];
		int				rc;

		at("fill", f, sizeof(f));
		(void)setenv("SWM_FILL", f, 1);
		tl.argv = sv;
		tl.typed = typed;
		tl.ntyped = sizeof(typed) / sizeof(typed[0]);
		tl.shown = 1;
		tl.intr_at = "Session to change, or add";
		tl.intr_n = 2;
		n0 = entries_of(store);
		rc = conf_of(espdev, efi, 0, c0, sizeof(c0), b) == 0 &&
		    n0 >= 0 ? tty_passwords(&tl) : -1;
		(void)unsetenv("SWM_FILL");
		ok = rc == INSTALL_EXIT_UNWRITTEN &&
		    strstr(tl.err, "interrupted: nothing taken") != NULL &&
		    tl.echo_on &&
		    conf_of(espdev, efi, 0, c[0], sizeof(c[0]), b) == 0 &&
		    strcmp(c0, c[0]) == 0 && entries_of(store) == n0;
		if (!ok)
			printf("\n    exit %d; stdout:\n%s    stderr:\n%s\n",
			    rc, tl.out, tl.err);
	}
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("Ctrl-C after an add wrote, left its images, or not 3");

	/*
	 * A uid once given is never given again: box2 takes
	 * the next, 500006, and goes; box3 then takes 500007, not box2's --
	 * what box2 left in a share is no new session's.  box3 goes too.
	 */
	TEST("swmtool session: a uid once given, never given again");
	ok = ok && session_run("lsu0", "add\nbox2\ncontainer\n6\n\n\n\n\n\n"
	    "done\n", sv) == 0 && conf_of(espdev, efi, 0, c[0], sizeof(c[0]),
	    b) == 0 && strstr(c[0], "session_uid[box2]\t= 500006\n") != NULL;
	ok = ok && session_run("lsu1", "box2\nyes\ndone\n", sv) == 0 &&
	    session_run("lsu2", "add\nbox3\ncontainer\n6\n\n\n\n\n\n"
	    "done\n", sv) == 0;
	for (s = 0; ok && s < 2; s++)
		ok = conf_of(espdev, efi, s, c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "session_uid[box3]\t= 500007\n") != NULL &&
		    strstr(c[s], "# session_uid_top\t\t= 6\n") != NULL;
	ok = ok && session_run("lsu3", "box3\nyes\ndone\n", sv) == 0;
	for (s = 0; ok && s < 2; s++)
		ok = conf_of(espdev, efi, s, c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "[box3]") == NULL &&
		    strstr(c[s], "# session_uid_top\t\t= 6\n") != NULL;
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a removed session's uid was given again");

	/*
	 * Four roots, the world's, vm2's (session_change kept it), vm3's
	 * and its viewer's, a shape's updated with the release as every
	 * root: update maps them all while the master is open, then runs
	 * xbps in each (the stand-in, laid in each).
	 */
	TEST("swmtool update-root: "
	    "every root of the world, its own, its VMs' and its shapes'");
	{
		uint8_t	 m[KEYS_MASTER_LEN];
		char	 smnt[600], own[64], vm2[64], got[600], pf[600], *uv[8];
		char	*sl;

		(void)strlcpy(smnt, store, sizeof(smnt));
		if ((sl = strrchr(smnt, '/')) != NULL)
			*sl = '\0';
		ok = ok && mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
		ok = ok && unwrap(efi, users[0], passes[0], m) == 0;
		(void)umount(efi);
		ok = ok && in_store(store, c[0], "session_image", "ab", own,
		    sizeof(own)) && in_store(store, c[0], "session_image",
		    "vm2", vm2, sizeof(vm2)) && root_standin(smnt, m, own) ==
		    0 && root_standin(smnt, m, vm2) == 0 &&
		    root_standin(smnt, m, r[0][1]) == 0 &&
		    root_standin(smnt, m, shp[0]) == 0;
		at("pwu4", pf, sizeof(pf));
		puts_to(pf, "marco banana12\n", 0600);
		uv[0] = swmtool;
		uv[1] = w_update;
		uv[2] = w_passwords;
		uv[3] = pf;
		uv[4] = w_esp;
		uv[5] = espdev;
		uv[6] = (char *)users[0];
		uv[7] = NULL;
		(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
		ok = ok && run_log("lu4", NULL, NULL, uv) == 0 &&
		    logged("lu4", "Updating the packages of 4 roots... ") &&
		    !logged_quiet("lu4", "xbps: done") &&
		    root_holds(smnt, m, own, "added", got, sizeof(got)) &&
		    strcmp(got, UPDATED) == 0 &&
		    root_holds(smnt, m, vm2, "added", got, sizeof(got)) &&
		    strcmp(got, UPDATED) == 0 &&
		    root_holds(smnt, m, r[0][1], "added", got, sizeof(got)) &&
		    strcmp(got, UPDATED) == 0 &&
		    root_holds(smnt, m, shp[0], "added", got, sizeof(got)) &&
		    strcmp(got, UPDATED) == 0 && no_mappers();
		(void)unsetenv("SWM_XBPS");
		explicit_bzero(m, sizeof(m));
	}
	if (ok && !mounted_under(efi))
		PASS();
	else {
		show_log("lu4");
		FAILM("a root of the world not updated");
	}

	/*
	 * A box with no held GPU is not asked and keeps vm2's line; an
	 * NVIDIA one: the VM's filled root gets the set, NVIDIA's kernel
	 * side kept out first, from nonfree too; a new VM has the line.
	 */
	TEST("swmtool session: the held GPU asked, its packages in the root");
	{
		uint8_t	 m[KEYS_MASTER_LEN];
		char	 smnt[600], vm2[64], got[900], *sl;
		const char *const nv = "-R /.swmrepo -R "
		    INSTALL_REPO_DEFAULT " -R " INSTALL_REPO_DEFAULT
		    "/nonfree nvidia mesa-vulkan-nouveau "
		    "linux-firmware-nvidia wlroots0.20 fontconfig "
		    "xkeyboard-config nvtop\n";

		(void)strlcpy(smnt, store, sizeof(smnt));
		if ((sl = strrchr(smnt, '/')) != NULL)
			*sl = '\0';
		ok = mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
		ok = ok && unwrap(efi, users[0], passes[0], m) == 0;
		(void)umount(efi);
		ok = ok && conf_of(espdev, efi, 0, c[0], sizeof(c[0]), b) == 0 &&
		    in_store(store, c[0], "session_image", "vm2", vm2,
		    sizeof(vm2));
		ok = ok && session_run("lsg0", "vm2\nno\nguest\ndone\n", sv) ==
		    0 && !logged_quiet("lsg0", "for this VM?") &&
		    logged("lsg0", "nothing changed");
		gpu_sys("nvbox", "0x10de\n");
		(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
		ok = ok && session_run("lsg", "vm2\nno\nguest\n\ndone\n", sv) ==
		    0 && logged("lsg", "GPU 0000:01:00.0 10de:1234 for this VM? ") &&
		    logged("lsg", "session vm2: root gets GPU's packages") &&
		    root_holds(smnt, m, vm2, "etc/xbps.d/" ROOT_NVIDIA_FILE, got,
		    sizeof(got)) && strcmp(got, ROOT_NVIDIA_IGNORE) == 0 &&
		    root_holds(smnt, m, vm2, "added", got, sizeof(got)) &&
		    strlen(got) > strlen(nv) && strcmp(got + strlen(got) -
		    strlen(nv), nv) == 0 && no_mappers();
		(void)unsetenv("SWM_XBPS");
		ok = ok && session_run("lsg1", "add\nvm4\nvm\n8\n\n\n\ngraphics\n"
		    "\ndone\n", sv) == 0 && conf_of(espdev, efi, 0, c[0],
		    sizeof(c[0]), b) == 0 &&
		    strstr(c[0], "session_gpu[vm4]\t= graphics\n") != NULL;
		ok = ok && session_run("lsg2", "vm4\nyes\ndone\n", sv) == 0;
		explicit_bzero(m, sizeof(m));
		at("nogpu", got, sizeof(got));
		(void)setenv("SWM_SYS", got, 1);
	}
	if (ok && !mounted_under(efi))
		PASS();
	else {
		show_log("lsg0");
		show_log("lsg");
		show_log("lsg1");
		FAILM("the held GPU's questions or packages are wrong");
	}

	/*
	 * No --passwords: the repo asked first, as install asks it; a bad
	 * one asked again, Enter the default, a typed one taken.  With
	 * --repo it is not asked.  No terminal here, so the password then
	 * refuses: what was taken is said before it.
	 */
	TEST("swmtool update-root asks "
	    "the repo with no --repo; Enter, the default");
	{
		char	*uv[8];

		uv[0] = swmtool;
		uv[1] = w_update;
		uv[2] = w_esp;
		uv[3] = espdev;
		uv[4] = (char *)users[0];
		uv[5] = NULL;
		ok = script_run("lu5", "ftp://nope\n\n", NULL, uv) == 1 &&
		    logged("lu5", "Package repository? [" INSTALL_REPO_DEFAULT
		    "] ") && logged("lu5",
		    "'ftp://nope': not a URL or a path from /.") &&
		    !logged_quiet("lu5", "swmtool: repo:") &&
		    logged("lu5", "no terminal to ask on");
		ok = ok && script_run("lu6", "https://mirror.lan/current\n",
		    NULL, uv) == 1 &&
		    logged("lu6", "no terminal to ask on") &&
		    !logged_quiet("lu6", "swmtool: repo:");
		uv[2] = w_repo;
		uv[3] = (char *)"https://mirror.lan/current";
		uv[4] = w_esp;
		uv[5] = espdev;
		uv[6] = (char *)users[0];
		uv[7] = NULL;
		ok = ok && script_run("lu7", "\n", NULL, uv) == 1 &&
		    !logged_quiet("lu7", "Package repository") &&
		    !logged_quiet("lu7", "swmtool: repo:") &&
		    logged("lu7", "no terminal to ask on") && no_mappers();
	}
	/* On a terminal, Enter: the root's xbps gets the default repo. */
	{
		static struct tty_leg	 tl;
		static const char	*typed[1];
		uint8_t			 m[KEYS_MASTER_LEN];
		char			 smnt[600], own[64], got[2048], *uv[6];
		char			*sl;
		const char		*want;

		(void)strlcpy(smnt, store, sizeof(smnt));
		if ((sl = strrchr(smnt, '/')) != NULL)
			*sl = '\0';
		uv[0] = swmtool;
		uv[1] = w_update;
		uv[2] = w_esp;
		uv[3] = espdev;
		uv[4] = (char *)users[0];
		uv[5] = NULL;
		typed[0] = passes[0];
		tl.argv = uv;
		tl.first = "\n";
		tl.typed = typed;
		tl.ntyped = 1;
		(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
		ok = ok && tty_passwords(&tl) == 0;
		(void)unsetenv("SWM_XBPS");
		ok = ok && mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
		ok = ok && unwrap(efi, users[0], passes[0], m) == 0;
		(void)umount(efi);
		want = updated("", "-R /.swmrepo -R " INSTALL_REPO_DEFAULT
		    " -R " INSTALL_REPO_DEFAULT "/nonfree");
		ok = ok && in_store(store, c[0], "session_image", "ab", own,
		    sizeof(own)) && root_holds(smnt, m, own, "added", got,
		    sizeof(got)) && strlen(got) >= strlen(want) &&
		    strcmp(got + strlen(got) - strlen(want), want) == 0 &&
		    no_mappers();
		explicit_bzero(m, sizeof(m));
		if (!ok)
			printf("\n    lu5 tty: stdout:\n%s    stderr:\n%s",
			    tl.out, tl.err);
	}
	if (ok && !mounted_under(efi))
		PASS();
	else {
		show_log("lu5");
		FAILM("the repo not asked, or asked with --repo");
	}

	/*
	 * swmtool update with swmdata open (here at smnt, the hook's mount
	 * point): it opens and closes its own, so it refuses before anything
	 * is asked or written -- the repo, a password, a slot.  The update
	 * itself, swmdata opened and closed, is unlock_leg's.
	 */
	TEST("swmtool update refused with swmdata open: nothing asked");
	{
		char	 pf[600], rel[600], lines[160], smnt[600], *uv[10];
		char	*sl;

		(void)strlcpy(smnt, store, sizeof(smnt));
		if ((sl = strrchr(smnt, '/')) != NULL)
			*sl = '\0';
		release_of("relu", 0, REL_VERSION + 5, REL_DATE, "");
		at("relu/" APPLIANCE_IMAGE, rel, sizeof(rel));
		at("pwu8", pf, sizeof(pf));
		(void)snprintf(lines, sizeof(lines), "%s %s\n%s %s\n",
		    users[0], passes[0], users[1], passes[1]);
		puts_to(pf, lines, 0600);
		(void)setenv("SWM_SWMDATA", smnt, 1);
		uv[0] = swmtool;
		uv[1] = (char *)"update";
		uv[2] = w_esp;
		uv[3] = espdev;
		uv[4] = rel;
		uv[5] = NULL;
		ok = script_run("lu8", "\n", NULL, uv) != 0 &&
		    logged("lu8", "update: swmdata open already") &&
		    !logged_quiet("lu8", "Package repository") &&
		    !logged_quiet("lu8", "no terminal to ask on");
		uv[4] = w_repo;
		uv[5] = (char *)"https://mirror.lan/current";
		uv[6] = w_passwords;
		uv[7] = pf;
		uv[8] = rel;
		uv[9] = NULL;
		ok = ok && run_log("lu9", NULL, NULL, uv) != 0 &&
		    logged("lu9", "update: swmdata open already") &&
		    !logged_quiet("lu9", "] Writing ") &&
		    !logged_quiet("lu9", "The rescue and decoy worlds") &&
		    no_mappers();
		(void)unsetenv("SWM_SWMDATA");
	}
	if (ok && !mounted_under(efi))
		PASS();
	else {
		show_log("lu8");
		show_log("lu9");
		FAILM("update ran with swmdata open");
	}
}

/*
 * swmtool world, its first question unanswered (its input's end, as
 * Ctrl-C gives it): exit 3, keys.wrap's slots as they were.
 */
static void
world_unasked(char *espdev, const char *efi)
{
	char	pf[600], *wv[7];
	int	n0;

	TEST("swmtool world: a question unanswered: exit 3, nothing "
	    "written");
	at("pwwu", pf, sizeof(pf));
	puts_to(pf, "marco banana12\n", 0600);
	wv[0] = swmtool;
	wv[1] = w_world;
	wv[2] = w_passwords;
	wv[3] = pf;
	wv[4] = w_esp;
	wv[5] = espdev;
	wv[6] = NULL;
	n0 = slots_of(espdev, efi);
	if (n0 > 0 && script_run("lwu", "", "fill", wv) ==
	    INSTALL_EXIT_UNWRITTEN && slots_of(espdev, efi) == n0 &&
	    !mounted_under(efi))
		PASS();
	else
		FAILM("a world run with its question unanswered wrote, or "
		    "not 3");
}

/*
 * swmtool world on the install session_add_legs left: w2, an A/B world,
 * added -- both slots open, each with its config and root, one home --
 * the install's worlds still open; a credential that opens a world
 * already refused; the world that opened not removed; w2 removed, its
 * slots and images gone, its kernel store laid at the add and gone, and
 * its held GPUs' records in swmdata.
 */
static void
world_legs(char *espdev, const char *efi, const char *store)
{
	static const char	 add[] = "add\nab\nw2\nw2a\nw2b\ncontainer\n"
	    "\n\n\n\nyes\nyes\n\n\n";
	char			 pf[600], nf[600], c[2][4096], lab[4][64];
	char			 td[POINTS_DIR_MAX + 1], tdp[PATH_MAX];
	char			 tf[PATH_MAX + 16];
	char			 sd[600], sa[600], g[3][KEYS_BLOB_NAME_LEN + 1];
	char			 ga[700];
	char			 an[KEYS_POINT_NAME_LEN + 1], anp[2][700];
	uint8_t			 m0[KEYS_MASTER_LEN], *was = NULL, *is = NULL;
	uint8_t			 m2[KEYS_MASTER_LEN], kk[KEYS_DATA_KEY_LEN];
	char			 sname[KEYS_BLOB_NAME_LEN + 1];
	char			 kname[KEYS_BLOB_NAME_LEN + 1] = "", kmnt[600];
	struct dmcrypt		 kdc;
	size_t			 wlen = 0, ilen = 0;
	char			 p[700], *wv[9];
	uint8_t			 b[KEYS_CONFIG_BOOT_LEN];
	struct stat		 sb;
	int			 ok, s, ne, ns, ng, n0, fd;

	TEST("swmtool world add: an A/B world, its configs, roots and home");
	at("pwwo", pf, sizeof(pf));
	puts_to(pf, "marco banana12\n", 0600);
	at("pwwn", nf, sizeof(nf));
	puts_to(nf, "w2a grape123\nw2b lemon123\n", 0600);
	wv[0] = swmtool;
	wv[1] = w_world;
	wv[2] = w_passwords;
	wv[3] = pf;
	wv[4] = w_new;
	wv[5] = nf;
	wv[6] = w_esp;
	wv[7] = espdev;
	wv[8] = NULL;
	n0 = slots_of(espdev, efi);
	/* The opener's share blob, which an add leaves byte for byte. */
	ok = mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
	if (ok) {
		ok = unwrap(efi, "marco", "banana12", m0) == 0 &&
		    keys_blob_name(m0, KEYS_BLOB_SHARE, NULL, sname) == 0;
		explicit_bzero(m0, sizeof(m0));
		(void)umount(efi);
	}
	(void)snprintf(p, sizeof(p), "%s/%s", store, sname);
	ok = ok && (was = slurp(p, &wlen)) != NULL;
	/* The machine's NICs (nic_sys), swmdata open at a tmpfs of its own. */
	nic_sys("wnic");
	at("swma", sa, sizeof(sa));
	(void)mkdir(sa, 0700);
	ok = ok && mount("none", sa, "tmpfs", 0, "mode=0700") == 0;
	(void)setenv("SWM_SWMDATA", sa, 1);
	ok = ok && n0 > 0 && session_run("lwa", add, wv) == 0 &&
	    logged("lwa", "world: added") && slots_of(espdev, efi) == n0 + 2 &&
	    (is = slurp(p, &ilen)) != NULL && ilen == wlen &&
	    memcmp(is, was, wlen) == 0;
	free(was);
	free(is);
	for (s = 0; ok && s < 2; s++)
		ok = conf_as(espdev, efi, s ? "w2b" : "w2a", s ? "lemon123" :
		    "grape123", c[s], sizeof(c[s]), b) == 0 &&
		    strstr(c[s], "session_default\t\t= w2\n") != NULL &&
		    strstr(c[s], "\nnet_uplink\t\t= auto\n") != NULL &&
		    /* Its own share, its own session in it, as asked. */
		    strstr(c[s], "\nshare_dir\t\t= /share\n") != NULL &&
		    strstr(c[s], "\nsession_share[w2]\t= 1\n") != NULL &&
		    in_store(store, c[s], "session_image", "w2", lab[s],
		    sizeof(lab[s]));
	/* Its share: its blob a share's, the image in the store. */
	ok = ok && share_label_as(espdev, efi, store, "w2a", "grape123", lab[3],
	    sizeof(lab[3])) == 0;
	(void)snprintf(p, sizeof(p), "%s/%s", store, lab[3]);
	ok = ok && lstat(p, &sb) == 0 && S_ISREG(sb.st_mode);
	ok = ok && in_store(store, c[0], "session_home", "w2", lab[2],
	    sizeof(lab[2])) && strcmp(lab[0], lab[1]) == 0 &&
	    conf_of(espdev, efi, 0, c[1], sizeof(c[1]), b) == 0;
	/* The firmware: the opener's digest, the install's, in both slots. */
	{
		uint8_t	d0[KEYS_CONFIG_FW_LEN], d1[KEYS_CONFIG_FW_LEN];

		ok = ok && fw_of(espdev, efi, "marco", "banana12", d0) == 1 &&
		    memcmp(d0, fw_dg, sizeof(d0)) == 0;
		for (s = 0; ok && s < 2; s++)
			ok = fw_of(espdev, efi, s ? "w2b" : "w2a", s ?
			    "lemon123" : "grape123", d1) == 1 &&
			    memcmp(d1, d0, sizeof(d1)) == 0;
	}
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a world added is wrong, or the install's do not open");

	/*
	 * Its NICs, read as an install reads them: the world added's record
	 * of the one with no ROM image, approved at install; none of the card
	 * with a ROM; none made for the world that opened -- one file in all.
	 */
	TEST("swmtool world add: its record of each NIC with no ROM, its alone");
	{
		struct gpu_rom_id	nid[2];
		struct gpu_rom_rec	rec, seen;
		struct dirent		*de;
		DIR			*d = NULL;
		char			gd[700];
		int			gfd = -1, nrec = 0;

		memset(nid, 0, sizeof(nid));
		(void)strlcpy(nid[0].addr, "0000:02:00.0", sizeof(nid[0].addr));
		nid[0].vendor = 0x10ec;
		nid[0].device = 0x8168;
		(void)strlcpy(nid[1].addr, "0000:03:00.0", sizeof(nid[1].addr));
		nid[1].vendor = 0x168c;
		nid[1].device = 0x0042;
		nid[0].subvendor = nid[1].subvendor = 0x1458;
		nid[0].subdevice = nid[1].subdevice = 0xe000;
		memset(&seen, 0, sizeof(seen));
		seen.id = nid[0];
		seen.src = GPU_ROM_SRC_NONE;
		ok = mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
		if (ok) {
			ok = unwrap(efi, "w2a", "grape123", m2) == 0 &&
			    unwrap(efi, "marco", "banana12", m0) == 0;
			(void)umount(efi);
		}
		(void)snprintf(gd, sizeof(gd), "%s/%s", sa, SESSION_GPU_DIR);
		ok = ok &&
		    (gfd = open(gd, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 &&
		    gpu_rom_rec_read(gfd, m2, &nid[0], &rec) == 0 &&
		    gpu_rom_judge(0, &rec, &seen, NULL) == GPU_ROM_APPROVED &&
		    rec.how == GPU_ROM_HOW_INSTALL &&
		    gpu_rom_rec_read(gfd, m2, &nid[1], &rec) == 1 &&
		    gpu_rom_rec_read(gfd, m0, &nid[0], &rec) == 1 &&
		    (d = opendir(gd)) != NULL;
		while (ok && (de = readdir(d)) != NULL)
			nrec += de->d_name[0] != '.';
		if (d != NULL)
			(void)closedir(d);
		if (gfd >= 0)
			(void)close(gfd);
		explicit_bzero(m2, sizeof(m2));
		explicit_bzero(m0, sizeof(m0));
		ok = ok && nrec == 1;
	}
	if (ok)
		PASS();
	else {
		uint8_t	*got;
		size_t	 len;

		at("lwa", p, sizeof(p));
		if ((got = slurp(p, &len)) != NULL) {
			printf("\n--- lwa:\n%s", (char *)got);
			free(got);
		}
		FAILM("the world added has no NIC record, or another world "
		    "got one");
	}

	TEST("swmtool world: a failed fill leaves no blob, image or slot");
	puts_to(nf, "w4a grape123\nw4b lemon123\n", 0600);
	ne = entries(efi, espdev);
	ns = entries(store, NULL);
	/* swmdata mounted, the NICs there: no record of the world either. */
	(void)snprintf(ga, sizeof(ga), "%s/%s", sa, SESSION_GPU_DIR);
	ng = entries(ga, NULL);
	ok = ok && script_run("lwf", "add\nab\nw4\nw4a\nw4b\ncontainer\n"
	    "\n\n\n\nyes\nyes\n\n\n", "fill-bad", wv) != 0 && ne > 0 &&
	    ns > 0 && entries(efi, espdev) == ne &&
	    entries(store, NULL) == ns &&
	    conf_as(espdev, efi, "w4a", "grape123", c[1], sizeof(c[1]), b) !=
	    0 && conf_of(espdev, efi, 0, c[1], sizeof(c[1]), b) == 0;
	ok = ok && ng == 1 && entries(ga, NULL) == ng;
	(void)unsetenv("SWM_SWMDATA");
	(void)umount(sa);
	at("nogpu", p, sizeof(p));
	(void)setenv("SWM_SYS", p, 1);
	if (ok && !mounted_under(efi) && no_mappers())
		PASS();
	else {
		uint8_t	*got;
		size_t	 len;

		at("lwf", p, sizeof(p));
		if ((got = slurp(p, &len)) != NULL) {
			printf("\n--- lwf (ESP %d then %d, store %d then %d):\n%s",
			    ne, entries(efi, espdev), ns, entries(store, NULL),
			    (char *)got);
			free(got);
		}
		FAILM("a failed world add left something behind");
	}

	TEST("swmtool world: an add cut off before keys.wrap is reclaimed");
	{
		char	pw[600], j[700];
		struct timespec	t1;
		int	cut, n1;

		puts_to(nf, "w5a grape123\nw5b lemon123\n", 0600);
		ne = entries(efi, espdev);
		ns = entries(store, NULL);
		n1 = slots_of(espdev, efi);
		(void)snprintf(j, sizeof(j), "%s/%s", store, PROVISION_ADDING);
		(void)setenv("SWM_CRASH", "1", 1);
		cut = script_run("lwc", "add\nab\nw5\nw5a\nw5b\ncontainer\n"
		    "\n\n\n\nyes\nyes\n\n\n", "fill", wv);
		(void)unsetenv("SWM_CRASH");
		ok = ok && cut != 0 && lstat(j, &sb) == 0 &&
		    entries(efi, espdev) > ne && entries(store, NULL) > ns &&
		    slots_of(espdev, efi) == n1;
		/* The next world, even one refused, reclaims it first. */
		at("pwwr", pw, sizeof(pw));
		puts_to(pw, "marco wrongpass9\n", 0600);
		wv[3] = pw;
		ok = ok && script_run("lwr", "add\n", "fill", wv) != 0 &&
		    logged("lwr", "reclaim: change of worlds cut off "
		    "before keys.wrap") && lstat(j, &sb) != 0 &&
		    errno == ENOENT &&
		    entries(efi, espdev) == ne && entries(store, NULL) == ns &&
		    slots_of(espdev, efi) == n1;
		/* The store's one time, though the world was refused. */
		t1.tv_sec = 0;
		ok = ok && one_mtime(store, &t1, 1);
		wv[3] = pf;
		if (ok && !mounted_under(efi) && no_mappers())
			PASS();
		else
			FAILM("an add cut off left files, or a reclaim took "
			    "more");

		TEST("swmtool world: an add cut off after keys.wrap stays");
		puts_to(nf, "w6a grape123\nw6b lemon123\n", 0600);
		(void)setenv("SWM_CRASH", "after", 1);
		cut = script_run("lwk", "add\nab\nw6\nw6a\nw6b\ncontainer\n"
		    "\n\n\n\nyes\nyes\n\n\n", "fill", wv);
		(void)unsetenv("SWM_CRASH");
		ok = ok && cut != 0 && lstat(j, &sb) == 0 &&
		    slots_of(espdev, efi) == n1 + 2;
		wv[3] = pw;
		ns = entries(store, NULL);
		ok = ok && script_run("lwq", "add\n", "fill", wv) != 0 &&
		    !logged("lwq", "reclaim:") && lstat(j, &sb) != 0 &&
		    errno == ENOENT && entries(store, NULL) == ns &&
		    slots_of(espdev, efi) == n1 + 2 &&
		    conf_as(espdev, efi, "w6a", "grape123", c[0], sizeof(c[0]),
		    b) == 0;
		/* Gone again, as a world is removed, for the legs after. */
		wv[3] = pf;
		ok = ok && session_run("lwy", "remove\n", wv) == 0 &&
		    slots_of(espdev, efi) == n1;
		if (ok && !mounted_under(efi) && no_mappers())
			PASS();
		else {
			const char *const	lg[] = { "lwk", "lwq", "lwy" };
			uint8_t			*got;
			size_t			 len, x;

			printf("\n--- cut %d, journal %d, slots %d (n1 %d), "
			    "store %d (was %d)\n", cut, lstat(j, &sb) == 0,
			    slots_of(espdev, efi), n1, entries(store, NULL),
			    ns);
			for (x = 0; x < 3; x++) {
				at(lg[x], p, sizeof(p));
				if ((got = slurp(p, &len)) != NULL) {
					printf("--- %s:\n%s", lg[x],
					    (char *)got);
					free(got);
				}
			}
			FAILM("a landed add's journal took its files, or "
			    "stayed");
		}

		TEST("swmtool world: a planted journal removes hex names alone");
		{
			char	jb[4096], hx[2 * KEYS_WRAP_WIRE_LEN + 1];
			char	dummy[700], other[700], wp[700];
			uint8_t	*w = NULL;
			size_t	 wl = 0, x;

			(void)snprintf(dummy, sizeof(dummy), "%s/%s", store,
			    "0123456789abcdef0123456789abcdef");
			(void)snprintf(other, sizeof(other), "%s/zz", store);
			puts_to(dummy, "x", 0600);
			puts_to(other, "x", 0600);
			if (mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0) {
				(void)snprintf(wp, sizeof(wp), "%s/%s", efi,
				    PROVISION_WRAP_NAME);
				w = slurp(wp, &wl);
				(void)umount(efi);
			}
			for (x = 0; w != NULL && x < wl &&
			    x < KEYS_WRAP_WIRE_LEN; x++)
				(void)snprintf(hx + 2 * x, 3, "%02x", w[x]);
			free(w);
			(void)snprintf(jb, sizeof(jb), "swm-adding 2\nwrap %s\n"
			    "store ../zz\nesp %s\nstore zz\nstore "
			    "0123456789abcdef0123456789abcdef\n", wl > 0 ? hx :
			    "", PROVISION_WRAP_NAME);
			puts_to(j, jb, 0600);
			wv[3] = pw;
			ok = ok && wl > 0 &&
			    script_run("lwp", "add\n", "fill", wv) != 0 &&
			    logged("lwp", "1 of files removed") &&
			    lstat(dummy, &sb) != 0 && lstat(other, &sb) == 0 &&
			    slots_of(espdev, efi) == n1 &&
			    lstat(j, &sb) != 0;
			wv[3] = pf;
			(void)unlink(other);
			(void)unlink(dummy);
			if (ok && !mounted_under(efi))
				PASS();
			else
				FAILM("a planted journal removed what is not a "
				    "blob's or a label's name");
		}
	}

	TEST("swmtool world: a credential that opens a world is refused");
	puts_to(nf, "marco banana12\nw3b lemon123\n", 0600);
	ok = ok && session_run("lwr", "add\nab\nw3\nmarco\nw3b\ncontainer\n"
	    "\n\n\n\nyes\nyes\n\n\n", wv) != 0 &&
	    logged("lwr", "open world already");
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a world that opens with a credential in use was added");

	TEST("swmtool world remove: whole, slots and images, not the opener");
	puts_to(nf, "marco banana12\nmarcob cherry12\n", 0600);
	ok = ok && session_run("lwx", "remove\n", wv) != 0 &&
	    logged("lwx", "world that opened is not removed");
	/* Half an A/B world is not removed. */
	puts_to(nf, "w2a grape123\n", 0600);
	ok = ok && session_run("lwh", "remove\n", wv) != 0 &&
	    logged("lwh", "says two slots: give each") &&
	    slots_of(espdev, efi) == n0 + 2;
	puts_to(nf, "w2a grape123\nw2b lemon123\n", 0600);
	/*
	 * Held GPUs' records in swmdata's gpu, a tmpfs here: w2's record and
	 * note go with it, the opener's record stays (gpu_recs_del).
	 */
	at("swmd", sd, sizeof(sd));
	(void)mkdir(sd, 0700);
	ok = ok && mount("none", sd, "tmpfs", 0, "mode=0700") == 0;
	if (ok) {
		(void)snprintf(p, sizeof(p), "%s/gpu", sd);
		ok = mkdir(p, 0700) == 0 &&
		    mount(espdev, efi, "vfat", MS_RDONLY, NULL) == 0;
	}
	if (ok) {
		ok = unwrap(efi, "w2a", "grape123", m2) == 0 &&
		    unwrap(efi, "marco", "banana12", m0) == 0;
		(void)umount(efi);
		ok = ok && gpu_rec_plant(sd, m2, KEYS_BLOB_GPU, g[0]) == 0 &&
		    gpu_rec_plant(sd, m2, KEYS_BLOB_GPU_NOTE, g[1]) == 0 &&
		    gpu_rec_plant(sd, m0, KEYS_BLOB_GPU, g[2]) == 0;
		/* Its kernel store, laid at the add: named and keyed by m2. */
		ok = ok && keys_blob_name(m2, KEYS_BLOB_KERNELS, NULL,
		    kname) == 0 && keys_data_key(m2, kname, kk) == 0;
		(void)snprintf(p, sizeof(p), "%s/%s", store, kname);
		if (ok && (ok = dom0_mount(p, kk, "kern", &kdc, kmnt,
		    sizeof(kmnt)) == 0)) {
			(void)snprintf(p, sizeof(p), "%s/" KERNELS_DIR "/index",
			    kmnt);
			ok = lstat(p, &sb) == 0 && S_ISREG(sb.st_mode);
			dom0_umount(kmnt, &kdc);
		}
		explicit_bzero(kk, sizeof(kk));

		/* Its home's anchor, and one a cut left half moved. */
		ok = ok && keys_anchor_name(m2, lab[2], an) == 0;
		(void)snprintf(anp[0], sizeof(anp[0]), "%s/%s", store, an);
		(void)snprintf(anp[1], sizeof(anp[1]), "%s/%s.new", store, an);
		for (s = 0; ok && s < 2; s++)
			ok = (fd = open(anp[s], O_WRONLY | O_CREAT | O_EXCL |
			    O_CLOEXEC, 0600)) >= 0 && close(fd) == 0;
		/* Its session's directory, a point and a record in it. */
		ok = ok && keys_tt_dir(m2, "w2", td) == 0;
		(void)snprintf(tdp, sizeof(tdp), "%s/" POINTS_STORE_DIR, store);
		(void)mkdir(tdp, 0700);
		(void)snprintf(tdp, sizeof(tdp), "%s/" POINTS_STORE_DIR "/%s",
		    store, td);
		ok = ok && mkdir(tdp, 0700) == 0;
		for (s = 0; ok && s < 2; s++) {
			(void)snprintf(tf, sizeof(tf), "%s/%s", tdp, s == 0 ?
			    "20261028T10Z" : "record");
			ok = (fd = open(tf, O_WRONLY | O_CREAT | O_EXCL |
			    O_CLOEXEC, 0600)) >= 0 && close(fd) == 0;
		}
		explicit_bzero(m2, sizeof(m2));
		explicit_bzero(m0, sizeof(m0));
		(void)setenv("SWM_SWMDATA", sd, 1);
	}
	ok = ok && session_run("lwd", "remove\n", wv) == 0 &&
	    logged("lwd", "world: removed\n") && conf_as(espdev, efi, "w2a",
	    "grape123", c[0], sizeof(c[0]), b) != 0 && conf_as(espdev, efi,
	    "w2b", "lemon123", c[0], sizeof(c[0]), b) != 0 &&
	    conf_of(espdev, efi, 1, c[1], sizeof(c[1]), b) == 0 &&
	    slots_of(espdev, efi) == n0;
	for (s = 0; ok && s < 3; s++) {
		(void)snprintf(p, sizeof(p), "%s/%s", store, lab[s]);
		ok = lstat(p, &sb) != 0 && errno == ENOENT;
	}
	/* Its home's anchor and a half-moved one go with it. */
	for (s = 0; ok && s < 2; s++)
		ok = lstat(anp[s], &sb) != 0 && errno == ENOENT;
	/* Its session's directory, and what was in it. */
	ok = ok && lstat(tdp, &sb) != 0 && errno == ENOENT;
	/* Its share stays: share data is never deleted. */
	(void)snprintf(p, sizeof(p), "%s/%s", store, lab[3]);
	ok = ok && lstat(p, &sb) == 0;
	(void)unsetenv("SWM_SWMDATA");
	/* Its kernel store goes with it. */
	(void)snprintf(p, sizeof(p), "%s/%s", store, kname);
	ok = ok && lstat(p, &sb) != 0 && errno == ENOENT;
	for (s = 0; s < 3; s++) {
		(void)snprintf(p, sizeof(p), "%s/gpu/%s", sd, g[s]);
		ok = ok && (s < 2 ? lstat(p, &sb) != 0 && errno == ENOENT :
		    lstat(p, &sb) == 0);
	}
	(void)umount(sd);
	(void)rmdir(sd);
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a world removed stays, or the opener was removed");
}

/*
 * swmtool session on a one-slot world, by its one credential: rescue's own
 * session changed (its network, language) in its one config; the decoy's
 * listed.  One credential of an A/B world is refused: no half changed.
 */
static void
session_one_slot(char *espdev, const char *efi)
{
	char		 pf[600], c[4096], *sv[8];
	uint8_t		 b[KEYS_CONFIG_BOOT_LEN];
	int		 ok;

	TEST("swmtool session: a one-slot world by its one credential");
	at("pws1", pf, sizeof(pf));
	sv[0] = swmtool;
	sv[1] = w_session;
	sv[2] = w_passwords;
	sv[3] = pf;
	sv[4] = w_esp;
	sv[5] = espdev;
	sv[6] = NULL;
	sv[7] = NULL;
	puts_to(pf, "marco banana12\n", 0600);
	ok = session_run("ls1h", "done\n", sv) != 0 &&
	    logged("ls1h", "says two slots: give each of them");
	puts_to(pf, "rescue rescue12\n", 0600);
	ok = ok && session_run("ls1r", "rescue\nnone\n16384\ndone\n", sv) ==
	    0 && logged("ls1r", "session: written") &&
	    conf_as(espdev, efi, "rescue", "rescue12", c, sizeof(c), b) == 0 &&
	    strstr(c, "session_net[rescue]\t= none\n") != NULL &&
	    strstr(c, "session_env[rescue]\t= LANG=C.UTF-8\n") != NULL;
	puts_to(pf, "decoy decoy123\n", 0600);
	sv[6] = (char *)"list";
	ok = ok && session_run("ls1d", "", sv) == 0 &&
	    logged("ls1d", "orchid: vm");
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a one-slot world's session is not changed by its one "
		    "credential, or an A/B world's half is");
}

/*
 * swmtool session with swmdata shut, as on the stick after an update:
 * list and dump read the config alone.  A change is unlock_leg's.
 */
static void
session_shut(const char *store, char *const sv[])
{
	char	gone[600], *lv[8];
	int	i, ok;

	TEST("swmtool session: swmdata shut: list and dump");
	at("nostore", gone, sizeof(gone));
	(void)setenv("SWM_STORE", gone, 1);
	for (i = 0; i < 6; i++)
		lv[i] = sv[i];
	lv[6] = (char *)"list";
	lv[7] = NULL;
	ok = session_run("sh1", "", lv) == 0 && logged("sh1", "ab: ");
	lv[6] = (char *)"dump";
	ok = ok && session_run("sh2", "", lv) == 0 &&
	    logged("sh2", "--- slot A's dom0.conf");
	(void)setenv("SWM_STORE", store, 1);
	if (ok)
		PASS();
	else
		FAILM("session needs swmdata to read");
}

/*
 * swmtool session on the install with ab's VM sessions vm1 and vm2 (its
 * ESP espdev mounted by the command at efi, the store store): vm1
 * removed, vm2's network nat, ab's network (host, off the menu beside the
 * switch, asked again), language and process limit -- in both
 * slots, vm2's held GPU too; every other line kept, the boot fields as they
 * were, vm1's images gone and vm2's kept; nothing asked to change, nothing
 * written.
 */
static void
session_change(char *espdev, const char *efi, const char *store,
    char lab[2][2][64])
{
	char		 pf[600], lines[160], *sv[7], c0[2][4096], c1[2][4096];
	char		 p[PATH_MAX];
	uint8_t		 b0[2][KEYS_CONFIG_BOOT_LEN], b1[2][KEYS_CONFIG_BOOT_LEN];
	struct stat	 sb;
	struct timespec	 t;
	int		 ok = 1, s, rc;

	c1[0][0] = c1[1][0] = '\0';
	TEST("swmtool session: a VM session removed, fields set, both slots");
	at("pwss", pf, sizeof(pf));
	(void)snprintf(lines, sizeof(lines), "%s %s\n%s %s\n", users[0],
	    passes[0], users[1], passes[1]);
	puts_to(pf, lines, 0600);
	sv[0] = swmtool;
	sv[1] = w_session;
	sv[2] = w_passwords;
	sv[3] = pf;
	/* --esp names the loop's ESP: the hooks are honoured on it alone. */
	sv[4] = w_esp;
	sv[5] = espdev;
	sv[6] = NULL;
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_STORE", store, 1);
	at("nogpu", p, sizeof(p));
	(void)setenv("SWM_SYS", p, 1);
	for (s = 0; s < 2; s++)
		ok = ok && conf_of(espdev, efi, s, c0[s], sizeof(c0[s]),
		    b0[s]) == 0;
	rc = session_run("lss0", "done\n", sv);
	ok = ok && rc == 0 && logged("lss0", "nothing changed");
	gpu_sys("amdbox", "0x1002\n");
	rc = session_run("lss", "vm1\nyes\nvm2\nno\nguest\ngraphics\nab\n"
	    "host\nnone\n16384\ndone\n", sv);
	at("nogpu", p, sizeof(p));
	(void)setenv("SWM_SYS", p, 1);
	ok = ok && rc == 0 && logged("lss", "session: written") &&
	    logged("lss", "'host' is not an answer. Type g, l, f or n.");
	for (s = 0; ok && s < 2; s++) {
		ok = conf_of(espdev, efi, s, c1[s], sizeof(c1[s]), b1[s]) ==
		    0 && memcmp(b0[s], b1[s], sizeof(b0[s])) == 0 &&
		    strstr(c1[s], "[vm1]") == NULL &&
		    strstr(c1[s], "= vm1\n") == NULL &&
		    strstr(c1[s], "session_net[vm2]\t= guest\n") != NULL &&
		    strstr(c1[s], "session_net[ab]\t= none\n") != NULL &&
		    strstr(c1[s], "session_env[ab]\t= LANG=C.UTF-8\n") !=
		    NULL && strstr(c1[s], "session_env[ab]\t= TERM=foot\n") !=
		    NULL && strstr(c1[s], "session_pids_max[ab]\t= 16384\n") !=
		    NULL && strstr(c1[s], "session_image[vm2]") != NULL &&
		    strstr(c1[s], "workspace_session[10]\t= vm2\n") != NULL &&
		    strstr(c1[s], "session_gpu[vm2]\t= graphics\n") != NULL &&
		    strstr(c1[s], "session_gpu[ab]") == NULL;
		(void)snprintf(p, sizeof(p), "%s/%s", store, lab[s][0]);
		ok = ok && lstat(p, &sb) != 0 && errno == ENOENT;
		(void)snprintf(p, sizeof(p), "%s/%s", store, lab[s][1]);
		ok = ok && lstat(p, &sb) == 0;
	}
	t.tv_sec = 0;
	ok = ok && one_mtime(store, &t, 1);
	if (ok && !mounted_under(efi))
		PASS();
	else {
		const char *const	logs[] = { "lss0", "lss" };
		uint8_t			*got;
		size_t			 len;

		for (s = 0; s < 2; s++) {
			at(logs[s], p, sizeof(p));
			if ((got = slurp(p, &len)) != NULL) {
				printf("\n--- %s:\n%s", logs[s], (char *)got);
				free(got);
			}
			printf("\n--- slot %d after:\n%s", s, c1[s]);
		}
		FAILM("a session change is wrong, or not in both slots");
	}
	session_add_legs(espdev, efi, store, sv);
	session_shut(store, sv);
	session_one_slot(espdev, efi);
	world_unasked(espdev, efi);
	world_legs(espdev, efi, store);
	firmware_legs(espdev, efi);
	(void)unsetenv("SWM_SYS");
	(void)unsetenv("SWM_STORE");
	(void)unsetenv("SWM_EFI");
}

/*
 * The firmware blob dg names, opened under user's disk key on the ESP
 * espdev mounted read-only at mnt: 1 it opens, 0 not, -1.
 */
static int
fw_blob_opens(const char *espdev, const char *mnt, const char *user,
    const char *pass, const uint8_t dg[KEYS_CONFIG_FW_LEN])
{
	uint8_t	m[KEYS_MASTER_LEN], disk[KEYS_DISK_KEY_LEN + 16];
	uint8_t	fwm[KEYS_MASTER_LEN], pt[256];
	int	rc = -1;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if (unwrap(mnt, user, pass, m) == 0 && open_blob(mnt, m,
	    KEYS_BLOB_DISK, NULL, disk, sizeof(disk)) == KEYS_DISK_KEY_LEN) {
		keys_firmware_master(disk, dg, fwm);
		rc = open_blob(mnt, fwm, KEYS_BLOB_FIRMWARE, NULL, pt,
		    sizeof(pt)) > 0;
	}
	(void)umount(mnt);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(fwm, sizeof(fwm));
	return (rc);
}

/* How many files the ESP espdev holds, mounted read-only at mnt; -1. */
static int
esp_files(const char *espdev, const char *mnt)
{
	struct dirent	*de;
	DIR		*d;
	int		 n = 0;

	if (mount(espdev, mnt, "vfat", MS_RDONLY, NULL) != 0)
		return (-1);
	if ((d = opendir(mnt)) == NULL)
		n = -1;
	else {
		while ((de = readdir(d)) != NULL)
			if (de->d_type == DT_REG)
				n++;
		(void)closedir(d);
	}
	(void)umount(mnt);
	return (n);
}

/* A test's firmware plaintext, one record of data, at dir/name; its dg. */
static void
fw_make(const char *name, const char *data, uint8_t dg[KEYS_CONFIG_FW_LEN])
{
	uint8_t	pt[128];
	size_t	len = 0, last = 0;

	if (keys_firmware_rec(pt, sizeof(pt), &len, &last,
	    "lib/firmware/fixture.fw", (const uint8_t *)data,
	    (uint32_t)strlen(data)) != 0)
		errx(1, "fw_make");
	keys_firmware_digest(pt, len, dg);
	at(name, fw_over, sizeof(fw_over));
	put(fw_over, (const char *)pt, len, 0644);
}

/* Whether user's config names dg (fw_of). */
static int
fw_is(const char *espdev, const char *efi, const char *user,
    const char *pass, const uint8_t dg[KEYS_CONFIG_FW_LEN])
{
	uint8_t	d[KEYS_CONFIG_FW_LEN];

	return (fw_of(espdev, efi, user, pass, d) == 1 &&
	    memcmp(d, dg, sizeof(d)) == 0);
}

/*
 * swmtool firmware refresh on the install's ESP, the firmware a test's
 * (SWM_FIRMWARE): A/B's configs take d2, its blob one file more beside
 * the install's; rescue and the decoy keep the install's, whose blob still
 * opens.  Again: nothing written, no file more.  Rescue's own: d2's blob
 * taken as it is, no file more.  Then d3 for B alone (a refresh cut short
 * after B), then A and B: A takes it, B is as it was, the blob reused.
 * The decoy names the install's to the end.  A wrong password: refused
 * before the pick is fetched, nothing written.
 */
static void
firmware_legs(char *espdev, const char *efi)
{
	uint8_t	d2[KEYS_CONFIG_FW_LEN], d3[KEYS_CONFIG_FW_LEN];
	char	pf[600], *fv[8];
	int	ok, n0, n1;

	TEST("swmtool firmware refresh: one world, a blob of its own");
	at("pwfw", pf, sizeof(pf));
	fv[0] = swmtool;
	fv[1] = w_firmware;
	fv[2] = w_refresh;
	fv[3] = w_passwords;
	fv[4] = pf;
	fv[5] = w_esp;
	fv[6] = espdev;
	fv[7] = NULL;
	fw_make("fw2", "fixture two\n", d2);
	n0 = esp_files(espdev, efi);
	puts_to(pf, "marco banana12\nmarcob cherry12\n", 0600);
	ok = n0 > 0 && run_log("lfw", NULL, NULL, fv) == 0 &&
	    logged("lfw", "takes new firmware from next boot") &&
	    fw_is(espdev, efi, "marco", "banana12", d2) &&
	    fw_is(espdev, efi, "marcob", "cherry12", d2) &&
	    fw_is(espdev, efi, "rescue", "rescue12", fw_dg) &&
	    fw_is(espdev, efi, "decoy", "decoy123", fw_dg) &&
	    fw_blob_opens(espdev, efi, "marco", "banana12", d2) == 1 &&
	    fw_blob_opens(espdev, efi, "rescue", "rescue12", fw_dg) == 1 &&
	    (n1 = esp_files(espdev, efi)) == n0 + 1;
	ok = ok && run_log("lfw2", NULL, NULL, fv) == 0 &&
	    logged("lfw2", "takes it already: nothing written") &&
	    esp_files(espdev, efi) == n1;
	puts_to(pf, "rescue rescue12\n", 0600);
	ok = ok && run_log("lfw3", NULL, NULL, fv) == 0 &&
	    logged("lfw3", "takes new firmware") &&
	    fw_is(espdev, efi, "rescue", "rescue12", d2) &&
	    esp_files(espdev, efi) == n1;
	fw_make("fw3", "fixture three\n", d3);
	puts_to(pf, "marcob cherry12\n", 0600);
	ok = ok && run_log("lfw4", NULL, NULL, fv) == 0 &&
	    fw_is(espdev, efi, "marcob", "cherry12", d3) &&
	    fw_is(espdev, efi, "marco", "banana12", d2) &&
	    esp_files(espdev, efi) == n1 + 1;
	puts_to(pf, "marco banana12\nmarcob cherry12\n", 0600);
	ok = ok && run_log("lfw5", NULL, NULL, fv) == 0 &&
	    logged("lfw5", "takes new firmware") &&
	    fw_is(espdev, efi, "marco", "banana12", d3) &&
	    fw_is(espdev, efi, "marcob", "cherry12", d3) &&
	    esp_files(espdev, efi) == n1 + 1 &&
	    fw_is(espdev, efi, "decoy", "decoy123", fw_dg);
	/* A wrong password: refused before the pick is fetched. */
	puts_to(pf, "marco wrong1234\n", 0600);
	ok = ok && run_log("lfw6", NULL, NULL, fv) != 0 &&
	    logged("lfw6", "wrong username or password") &&
	    !logged_quiet("lfw6", "bytes picked") &&
	    esp_files(espdev, efi) == n1 + 1;
	fw_over[0] = '\0';
	if (ok && !mounted_under(efi))
		PASS();
	else
		FAILM("a world's firmware is wrong, or another world's moved");
}

/* The mapping whose node is node, and only it, removed; the node too. */
static void
unlock_close_one(const char *node)
{
	struct stat	 sb;
	char		 p[128], name[160];
	pid_t		 pid = -1;
	FILE		*f;
	int		 st;

	if (stat(node, &sb) != 0 || !S_ISBLK(sb.st_mode))
		return;
	(void)snprintf(p, sizeof(p), "/sys/dev/block/%u:%u/dm/name",
	    major(sb.st_rdev), minor(sb.st_rdev));
	if ((f = fopen(p, "r")) != NULL) {
		if (fgets(name, sizeof(name), f) != NULL &&
		    strncmp(name, DMCRYPT_OPEN_PREFIX, 4) == 0 &&
		    (name[strcspn(name, "\n")] = '\0', (pid = fork()) == 0)) {
			execlp("dmsetup", "dmsetup", "remove", name, (char *)NULL);
			_exit(127);
		} else if (pid > 0)
			(void)waitpid(pid, &st, 0);
		(void)fclose(f);
	}
	(void)unlink(node);
}

/* unlock's swmdata: its crypt at node, then its join (swmdata.h). */
static void
unlock_close(const char *node)
{
	char	join[160];

	(void)snprintf(join, sizeof(join), "%s-join", node);
	unlock_close_one(node);
	unlock_close_one(join);
}

/*
 * swmtool unlock, as on the install stick: marco's credential opens
 * swmdata, partition 2 of dev (the hook: the box's own disk may carry the
 * label too), at the hook's mount point, the store in it; a wrong
 * password and a second unlock refused; its mapping closed after.
 */
static void
unlock_leg(char *espdev, const char *efi, const char *dev)
{
	char		 pf[600], top[600], p[700], user[] = "marco", *uv[8];
	char		 rel[600], *upv[10], *rv[11], *sv[8];
	char		 odev[64] = "", oesp[80], cmd[256];
	const char	*o;
	uint8_t		*lg;
	struct stat	 sb;
	size_t		 len;
	int		 ok, ok2, k;

	/*
	 * swmtool update with swmdata not open: both slots' credentials
	 * checked first, a wrong one refused before swmdata opens; then
	 * swmdata opened by slot A's, as unlock does, on the ESP's disk,
	 * before the boot image, then the roots in it; then closed.
	 */
	TEST("swmtool update: swmdata opened first, then the boot, the roots");
	at("pwun", pf, sizeof(pf));
	puts_to(pf, "marco banana12\nmarcob cherry13\n", 0600);
	at("swmun", top, sizeof(top));
	release_of("relun", 0, REL_VERSION + 6, REL_DATE, "");
	at("relun/" APPLIANCE_IMAGE, rel, sizeof(rel));
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_SWMDATA", top, 1);
	(void)snprintf(p, sizeof(p), "%sp2", dev);
	(void)setenv("SWM_SWMDATA_DEV", p, 1);
	(void)snprintf(p, sizeof(p), "%s/images", top);
	(void)setenv("SWM_STORE", p, 1);
	(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
	upv[0] = swmtool;
	upv[1] = (char *)"update";
	upv[2] = w_repo;
	upv[3] = (char *)"https://mirror.lan/current";
	upv[4] = w_passwords;
	upv[5] = pf;
	upv[6] = w_esp;
	upv[7] = espdev;
	upv[8] = rel;
	upv[9] = NULL;
	ok = run_log("lunb", NULL, "fill", upv) != 0 &&
	    logged("lunb", "wrong fallback username or password") &&
	    !logged_quiet("lunb", "Unlocking swmdata") &&
	    !logged_quiet("lunb", "The rescue and decoy worlds") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	puts_to(pf, "marco banana12\nmarcob cherry12\n", 0600);
	ok = ok && run_log("lunu", NULL, "fill", upv) == 0 &&
	    logged("lunu", "Updating VM kernels... done.\n"
	    "Updating the packages") &&
	    !logged_quiet("lunu", "swmdata: closed") &&
	    logged("lunu", "The rescue and decoy worlds are not updated.\n"
	    "To update each, run the update again with its username, and "
	    "no fallback username.\n") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	at("lunu", p, sizeof(p));
	lg = slurp(p, &len);
	ok = ok && lg != NULL && (o = strstr((char *)lg,
	    "Opening the data disk... ")) != NULL &&
	    strstr(o, "Writing the boot files... ") != NULL;
	free(lg);
	/* Slot B empty, slot A alone: no NOTE. */
	puts_to(pf, "marco banana12\n", 0600);
	ok = ok && run_log("lun1", NULL, "fill", upv) == 0 &&
	    logged("lun1", "Updating the packages") &&
	    !logged_quiet("lun1", "The rescue and decoy worlds") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	puts_to(pf, "marco banana12\nmarcob cherry12\n", 0600);
	/* session, as after an update on the stick: no unlock first. */
	sv[0] = swmtool;
	sv[1] = w_session;
	sv[2] = w_passwords;
	sv[3] = pf;
	sv[4] = w_esp;
	sv[5] = espdev;
	sv[6] = NULL;
	ok2 = session_run("luns", "done\n", sv) == 0 &&
	    logged("luns", "swmtool: swmdata: open at") &&
	    logged("luns", "nothing changed") &&
	    !logged_quiet("luns", "swmdata: closed") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	(void)unsetenv("SWM_XBPS");
	(void)unsetenv("SWM_STORE");
	(void)umount(top);
	unlock_close(unode);
	if (ok && !mounted_under(top))
		PASS();
	else {
		show_log("lunb");
		show_log("lunu");
		show_log("lun1");
		FAILM("update did not open swmdata first, or not the roots, or "
		    "left it open");
	}
	TEST("swmtool session: opens swmdata itself, closes it");
	if (ok2)
		PASS();
	else {
		show_log("luns");
		FAILM("session needs an unlock, or left swmdata open");
	}

	/*
	 * add and update-root with swmdata shut: opened by the world's
	 * credential, as update opens it, its step first; closed after,
	 * done or not.  open with swmdata shut: refused, none read.
	 */
	TEST("swmtool add, update-root: swmdata shut: opened, then closed");
	(void)snprintf(p, sizeof(p), "%s/images", top);
	(void)setenv("SWM_STORE", p, 1);
	(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
	puts_to(pf, "marco banana12\n", 0600);
	rv[0] = swmtool;
	rv[1] = w_add;
	rv[2] = w_passwords;
	rv[3] = pf;
	rv[4] = w_esp;
	rv[5] = espdev;
	rv[6] = user;
	rv[7] = (char *)"htop";
	rv[8] = NULL;
	ok = run_log("luad", NULL, "fill", rv) == 0 &&
	    logged("luad", "Opening the data disk... ") &&
	    logged("luad", "htop: ok\n") &&
	    !logged_quiet("luad", "swmtool: swmdata") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	rv[1] = w_update;
	rv[7] = NULL;
	ok = ok && run_log("luar", NULL, "fill", rv) == 0 &&
	    logged("luar", "Opening the data disk... ") &&
	    logged("luar", "Updating VM kernels... done.\n"
	    "Updating the packages of ") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	/* A wrong password: refused, swmdata not left open. */
	puts_to(pf, "marco banana13\n", 0600);
	rv[1] = w_add;
	rv[7] = (char *)"htop";
	ok = ok && run_log("luaw", NULL, "fill", rv) == 1 &&
	    logged("luaw", "wrong username or password") &&
	    !logged_quiet("luaw", "htop: ok") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	rv[1] = w_open;
	rv[7] = NULL;
	ok = ok && run_log("luao", NULL, "fill", rv) == 1 &&
	    logged("luao", "swmdata not open: swmtool unlock first") &&
	    !logged_quiet("luao", "wrong username or password") &&
	    lstat(unode, &sb) != 0 && !mounted_under(top);
	/*
	 * No --esp, swmdata shut: open, points and share refused before
	 * the ESP is asked or the password read.
	 */
	for (k = 0; k < 3; k++) {
		sv[0] = swmtool;
		sv[1] = (char *)(k == 0 ? "open" : k == 1 ? "points" :
		    "share");
		sv[2] = w_passwords;
		sv[3] = pf;
		sv[4] = k == 2 ? (char *)"join" : user;
		sv[5] = k == 2 ? user : NULL;
		sv[6] = k == 2 ? (char *)"work" : NULL;
		sv[7] = NULL;
		ok = ok && run_log("luas", NULL, "fill", sv) == 1 &&
		    logged("luas", "swmdata not open: swmtool unlock first") &&
		    !logged_quiet("luas", "ESP") &&
		    !logged_quiet("luas", "wrong username or password");
	}
	(void)unsetenv("SWM_XBPS");
	(void)unsetenv("SWM_STORE");
	if (ok)
		PASS();
	else {
		show_log("luad");
		show_log("luar");
		show_log("luaw");
		show_log("luao");
		show_log("luas");
		FAILM("add needs an unlock, or left swmdata open");
	}

	TEST("swmtool unlock: swmdata opens by a world's credential, once");
	puts_to(pf, "marco banana12\n", 0600);
	uv[0] = swmtool;
	uv[1] = w_unlock;
	uv[2] = w_passwords;
	uv[3] = pf;
	uv[4] = w_esp;
	uv[5] = espdev;
	uv[6] = user;
	uv[7] = NULL;
	puts_to(pf, "marco banana13\n", 0600);
	ok = run_log("lunw", NULL, "fill", uv) != 0 &&
	    logged("lunw", "wrong username or password") && !mounted_under(top);
	puts_to(pf, "marco banana12\n", 0600);
	ok = ok && run_log("lun", NULL, "fill", uv) == 0 &&
	    logged("lun", "swmtool: swmdata: open at");
	(void)snprintf(p, sizeof(p), "%s/images", top);
	ok = ok && stat(p, &sb) == 0 && S_ISDIR(sb.st_mode) &&
	    run_log("lun2", NULL, "fill", uv) != 0 &&
	    logged("lun2", "swmdata open already");
	/* update after an unlock: refused, it opens and closes its own. */
	puts_to(pf, "marco banana12\nmarcob cherry12\n", 0600);
	ok = ok && run_log("lunx", NULL, "fill", upv) != 0 &&
	    logged("lunx", "update: swmdata open already") &&
	    !logged_quiet("lunx", "] Writing ") && mounted_under(top);
	puts_to(pf, "marco banana12\n", 0600);
	/*
	 * update-root with that swmdata open, --esp another disk's (a
	 * second install's in the box): refused before a password is read.
	 */
	ok = ok && loop_disk("dother.img", 512, odev, sizeof(odev)) == 0;
	(void)snprintf(cmd, sizeof(cmd), "printf 'label: gpt\\nstart=1MiB, "
	    "size=8MiB, type=uefi\\n' | sfdisk -q '%s' >/dev/null 2>&1 && "
	    "udevadm settle", odev);
	ok = ok && system(cmd) == 0;
	(void)snprintf(oesp, sizeof(oesp), "%sp1", odev);
	(void)setenv("SWM_STORE", p, 1);
	rv[0] = swmtool;
	rv[1] = w_update;
	rv[2] = w_repo;
	rv[3] = (char *)"https://mirror.lan/current";
	rv[4] = w_passwords;
	rv[5] = pf;
	rv[6] = w_esp;
	rv[7] = oesp;
	rv[8] = user;
	rv[9] = NULL;
	ok = ok && run_log("luno", NULL, "fill", rv) != 0 &&
	    logged("luno", "not on disk of") &&
	    !logged_quiet("luno", "] Updating root");
	/*
	 * add with it open: --esp another disk's refused before the
	 * password is read (a wrong one, never said); the open one's
	 * taken, swmdata left open, no unlock of its own.
	 */
	puts_to(pf, "marco banana13\n", 0600);
	rv[1] = w_add;
	rv[8] = user;
	rv[9] = (char *)"htop";
	rv[10] = NULL;
	ok = ok && run_log("lunp", NULL, "fill", rv) == 1 &&
	    logged("lunp", "not on disk of") &&
	    !logged_quiet("lunp", "wrong username or password") &&
	    !logged_quiet("lunp", "htop: ok");
	puts_to(pf, "marco banana12\n", 0600);
	rv[7] = espdev;
	(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
	ok = ok && run_log("lunq", NULL, "fill", rv) == 0 &&
	    logged("lunq", "htop: ok\n") &&
	    !logged_quiet("lunq", "Unlocking swmdata") && mounted_under(top);
	/*
	 * No --esp, swmdata open: the ESP on swmdata's disk (store_disk),
	 * none listed or asked, though the box has others.
	 */
	sv[0] = swmtool;
	sv[1] = w_add;
	sv[2] = w_passwords;
	sv[3] = pf;
	sv[4] = user;
	sv[5] = (char *)"htop";
	sv[6] = NULL;
	ok = ok && run_log("lunr", NULL, "fill", sv) == 0 &&
	    logged("lunr", "SWM_STORE: test hook") &&
	    logged("lunr", "SWM_EFI: test hook") &&
	    logged("lunr", "htop: ok\n") && !logged_quiet("lunr", "ESP [") &&
	    !logged_quiet("lunr", "Unlocking swmdata") && mounted_under(top);
	(void)unsetenv("SWM_XBPS");
	(void)unsetenv("SWM_STORE");
	if (odev[0] != '\0')
		loop_free(odev);
	/* Unmounted, still mapped: refused too. */
	(void)umount(top);
	ok = ok && run_log("lun3", NULL, "fill", uv) != 0 &&
	    logged("lun3", "swmdata open already") && !mounted_under(top);
	unlock_close(unode);
	(void)unsetenv("SWM_SWMDATA_DEV");
	(void)unsetenv("SWM_SWMDATA");
	(void)unsetenv("SWM_EFI");
	if (ok && !mounted_under(top))
		PASS();
	else {
		show_log("lunw");
		show_log("lun");
		show_log("lun2");
		show_log("lunx");
		show_log("luno");
		show_log("lunp");
		show_log("lunq");
		show_log("lunr");
		show_log("lun3");
		FAILM("unlock did not open swmdata, or opened it twice");
	}
}

/*
 * swmtool add --session: the packages in the VM session vm1's root and
 * not in the world's own (root); open --session, that root alone; a name
 * no session of the world has, and
 * --session on update-root, refused with nothing installed.
 */
static void
add_session(char *espdev, const char *efi, const char *smnt,
    const uint8_t master[KEYS_MASTER_LEN], char lab[2][2][64],
    const char *root)
{
	char	 pf[600], store[300], got[600], *av[12];
	uint8_t	*b;
	size_t	 bl;
	int	 ok, fd = -1;

	TEST("swmtool add --session: the packages in that session's root; "
	    "open --session, that root alone");
	at("pwas", pf, sizeof(pf));
	puts_to(pf, "marco banana12\n", 0600);
	(void)snprintf(store, sizeof(store), "%s/images", smnt);
	(void)setenv("SWM_EFI", efi, 1);
	(void)setenv("SWM_STORE", store, 1);
	(void)setenv("SWM_XBPS", ADD_STANDIN, 1);
	av[0] = swmtool;
	av[1] = w_add;
	av[2] = w_esp;
	av[3] = espdev;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)"--session";
	av[7] = (char *)"vm1";
	av[8] = (char *)users[0];
	av[9] = (char *)"chromium";
	av[10] = NULL;
	ok = root_standin(smnt, master, lab[0][0]) == 0 &&
	    root_standin(smnt, master, root) == 0;
	ok = ok && run_log("las0", NULL, NULL, av) == 0 &&
	    logged("las0", "chromium: ok\n") && no_mappers() &&
	    root_holds(smnt, master, lab[0][0], "added", got, sizeof(got)) &&
	    strcmp(got, "-R /.swmrepo chromium\n") == 0 &&
	    !root_has(smnt, master, root, "added") &&
	    !root_has(smnt, master, lab[0][1], "added");
	/*
	 * open --session vm1: vm1's root alone at /mnt/marco/root, read-only
	 * (add's /added there), no home; closed.  With --rw, a write lands
	 * in vm1's root; with --point, refused.
	 */
	av[1] = w_open;
	av[9] = NULL;
	ok = ok && run_log("las3", NULL, NULL, av) == 0 &&
	    logged("las3", "world is open, read-only, at /mnt/marco\n");
	b = ok ? slurp("/mnt/marco/root/added", &bl) : NULL;
	ok = ok && b != NULL && strcmp((char *)b, "-R /.swmrepo chromium\n") ==
	    0 && access("/mnt/marco/home", F_OK) != 0 &&
	    (fd = open("/mnt/marco/root/w", O_WRONLY | O_CREAT | O_CLOEXEC,
	    0600)) < 0 && errno == EROFS;
	free(b);
	if (fd >= 0)
		(void)close(fd);
	av[1] = (char *)"close";
	av[2] = (char *)users[0];
	av[3] = NULL;
	ok = run_log("las4", NULL, NULL, av) == 0 && ok && no_mappers() &&
	    access("/mnt/marco", F_OK) != 0;
	av[1] = w_open;
	av[2] = w_rw;
	av[3] = w_esp;
	av[4] = espdev;
	av[5] = w_passwords;
	av[6] = pf;
	av[7] = (char *)"--session";
	av[8] = (char *)"vm1";
	av[9] = (char *)users[0];
	av[10] = NULL;
	ok = ok && run_log("las5", NULL, NULL, av) == 0 &&
	    logged("las5", "world is open, read-write, at /mnt/marco\n");
	if (ok)
		puts_to("/mnt/marco/root/w", "vm1's\n", 0600);
	av[1] = (char *)"close";
	av[2] = (char *)users[0];
	av[3] = NULL;
	ok = run_log("las6", NULL, NULL, av) == 0 && ok && no_mappers() &&
	    root_holds(smnt, master, lab[0][0], "w", got, sizeof(got)) &&
	    strcmp(got, "vm1's\n") == 0 && !root_has(smnt, master, root, "w");
	av[1] = w_open;
	av[2] = w_point;
	av[3] = (char *)"1";
	av[4] = w_esp;
	av[5] = espdev;
	av[6] = w_passwords;
	av[7] = pf;
	av[8] = (char *)"--session";
	av[9] = (char *)"vm1";
	av[10] = (char *)users[0];
	av[11] = NULL;
	ok = ok && run_log("las7", NULL, NULL, av) == 2 &&
	    logged("las7", "usage: swmtool open ") &&
	    !logged_quiet("las7", "swmtool add") && no_mappers() &&
	    access("/mnt/marco", F_OK) != 0;
	av[1] = w_add;
	av[2] = w_esp;
	av[3] = espdev;
	av[4] = w_passwords;
	av[5] = pf;
	av[6] = (char *)"--session";
	av[8] = (char *)users[0];
	av[9] = (char *)"chromium";
	/* No session nope: refused, nothing installed. */
	av[7] = (char *)"nope";
	ok = ok && run_log("las1", NULL, NULL, av) == 1 &&
	    logged("las1", "add: no session nope") &&
	    !logged_quiet("las1", "xbps: done") && no_mappers() &&
	    !root_has(smnt, master, root, "added");
	/* update-root updates every root: --session is add's alone. */
	av[1] = w_update;
	av[7] = (char *)"vm1";
	av[9] = NULL;
	ok = ok && run_log("las2", NULL, NULL, av) == 2 &&
	    logged("las2", "usage: swmtool update-root ") &&
	    !logged_quiet("las2", "swmtool add");
	(void)unsetenv("SWM_EFI");
	(void)unsetenv("SWM_STORE");
	(void)unsetenv("SWM_XBPS");
	explicit_bzero(pf, sizeof(pf));
	if (ok)
		PASS();
	else {
		show_log("las0");
		show_log("las1");
		show_log("las2");
		show_log("las3");
		show_log("las5");
		show_log("las7");
		FAILM("not in vm1's root alone, open --session wrong, or a "
		    "wrong name not refused");
	}
}

static void
session_legs(void)
{
	static const char *const	vm[2] = { "vm1", "vm2" };
	uint8_t				m[2][KEYS_MASTER_LEN];
	uint8_t				disk[KEYS_DISK_KEY_LEN];
	uint8_t				key[KEYS_DATA_KEY_LEN];
	uint8_t				*got;
	struct keys_config		cfg;
	struct dmcrypt			dcs, dci;
	char				dev[64], p[600], esp[600], smnt[256];
	char				mnt2[256], pw[512], buf[8192];
	char				conf[4096];
	char				want[64], lab[2][2][64], root[64];
	size_t				i, j, len, pl = 0;
	int				ok;

	TEST("a VM session's image, its slots' one, opens by its world's master");
	for (i = 0; i < 4; i++)
		pl += (size_t)snprintf(pw + pl, sizeof(pw) - pl, "%s %s\n",
		    users[i], passes[i]);
	at("pwvm", p, sizeof(p));
	put(p, pw, pl, 0600);
	if (loop_disk("dvm.img", 512, dev, sizeof(dev)) != 0) {
		FAILM("no loop disk");
		return;
	}
	answer_at("vmr.conf", "us", dev, "UTC", REPO,
	    EXTRA_DEFAULT VMS "swap = none\n");
	ok = install("vmr.conf", "pwvm", "rel", "fill", "lvm", 0) == 0;
	at("espvm", esp, sizeof(esp));
	(void)mkdir(esp, 0700);
	(void)snprintf(p, sizeof(p), "%sp1", dev);
	ok = ok && mount(p, esp, "vfat", MS_RDONLY, NULL) == 0;
	for (i = 0; ok && i < 2; i++) {
		ok = unwrap(esp, users[i], passes[i], m[i]) == 0 &&
		    (len = (size_t)open_blob(esp, m[i], KEYS_BLOB_CONFIG,
		    users[i], (uint8_t *)buf, sizeof(buf) - 1)) > 0 &&
		    keys_config_parse((uint8_t *)buf, len, &cfg) == 0 &&
		    cfg.len[KEYS_CONFIG_CONF] < sizeof(conf);
		if (!ok)
			break;
		memcpy(conf, cfg.f[KEYS_CONFIG_CONF],
		    cfg.len[KEYS_CONFIG_CONF]);
		conf[cfg.len[KEYS_CONFIG_CONF]] = '\0';
		ok = conf_label(conf, "session_image", "ab", root,
		    sizeof(root)) == 0;
		for (j = 0; ok && j < 2; j++)
			ok = conf_label(conf, "session_image", vm[j], lab[i][j],
			    sizeof(lab[i][j])) == 0 &&
			    strcmp(lab[i][j], root) != 0;
	}
	/* A and B name one image a session: they switch only the boot image. */
	ok = ok && strcmp(lab[0][0], lab[1][0]) == 0 &&
	    strcmp(lab[0][1], lab[1][1]) == 0 &&
	    strcmp(lab[0][0], lab[0][1]) != 0 &&
	    memcmp(m[0], m[1], sizeof(m[0])) == 0 &&
	    open_blob(esp, m[0], KEYS_BLOB_DISK, NULL, disk, sizeof(disk)) ==
	    KEYS_DISK_KEY_LEN;
	(void)umount(esp);
	/* swmdata is partition 2: no swap. */
	(void)snprintf(p, sizeof(p), "%sp2", dev);
	ok = ok && dom0_mount(p, disk, "swmvm", &dcs, smnt, sizeof(smnt)) ==
	    0;
	if (ok) {
		for (i = 0; ok && i < 4; i++) {
			(void)snprintf(p, sizeof(p), "%s/images/%s", smnt,
			    lab[i / 2][i % 2]);
			ok = keys_data_key(m[i / 2], lab[i / 2][i % 2],
			    key) == 0 && dom0_mount(p, key, "vmimg", &dci, mnt2,
			    sizeof(mnt2)) == 0;
			if (!ok)
				break;
			(void)snprintf(p, sizeof(p), "%s/mark", mnt2);
			(void)snprintf(want, sizeof(want), "%s shell,firefox "
			    "htop,mpv nohome\n", vm[i % 2]);
			got = slurp(p, &len);
			ok = got != NULL && strcmp((char *)got, want) == 0;
			free(got);
			dom0_umount(mnt2, &dci);
		}
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/images", smnt);
			(void)snprintf(mnt2, sizeof(mnt2), "%sp1", dev);
			add_session(mnt2, esp, smnt, m[0], lab, root);
			session_change(mnt2, esp, p, lab);
		}
		dom0_umount(smnt, &dcs);
		(void)snprintf(mnt2, sizeof(mnt2), "%sp1", dev);
		unlock_leg(mnt2, esp, dev);
	}
	loop_free(dev);
	explicit_bzero(m, sizeof(m));
	explicit_bzero(disk, sizeof(disk));
	explicit_bzero(key, sizeof(key));
	if (ok && no_mappers())
		PASS();
	else {
		at("lvm", p, sizeof(p));
		if ((got = slurp(p, &len)) != NULL) {
			printf("\n%s", (char *)got);
			free(got);
		}
		FAILM("a VM session's image, its label or its key is wrong");
	}
}

/* The release directory read whole. */
static void
release_dir(struct built *b)
{
	char		 buf[8192];
	int		 ok;

	TEST("the release directory is read");
	b->answer = "a.conf";
	b->release = "rel";
	ok = caught(build, b, buf, sizeof(buf)) == 0 &&
	    b->app.media.keymaps != NULL &&
	    b->app.media.imagelen == 4096 + KEYS_IMAGE_PREFIX_LEN;
	if (ok)
		PASS();
	else
		FAILM(buf);
	unbuild(b);
}

/*
 * The devices approved at install (nic_allow, rom_approve), and an
 * update's reseal of a NIC record for the new net VM kernel.
 */
static void
nic_rom(struct built *b)
{
	char		 p[600], q[600];
	size_t		 i;
	int		 ok;

	TEST("approvals: F5's NIC record and F9's ROM record, at install");
	{
		struct install_answer	 ans;
		struct appliance	 app;
		struct gpu_nic_rec	 nr;
		struct gpu_rom_rec	 rr, seen;
		struct dev_box		 db;
		struct gpu_rom_id	 nid;
		uint8_t			 m[KEYS_MASTER_LEN];
		uint8_t			 kern[32], bx[32];
		uint8_t			 env[KEYS_BLOB_OVERHEAD +
					     GPU_ROM_NOTE_LEN];
		char			 sys[512], ks[600], hex[65];
		char			 gd[400], extra[600];
		char			 nm[KEYS_BLOB_NAME_LEN + 1];
		size_t			 len, g;
		int			 gfd = -1, why;

		dev_sys("apsys", 0, sys, sizeof(sys));
		at("rel/" APPLIANCE_KERNELS_NAME, ks, sizeof(ks));
		ok = appliance_rom_read(sys, "0000:59:00.0", &seen) == 0 &&
		    seen.src == GPU_ROM_SRC_CARD && seen.len == 65536 &&
		    seen.watched == 0;
		for (i = 0; i < 32; i++)
			(void)snprintf(hex + 2 * i, 3, "%02x", seen.sha[i]);
		(void)snprintf(extra, sizeof(extra), "%s"
		    "nic_allow[0000:59:00.0] = 8086:15f3:8086:0000\n"
		    "rom_approve[0000:59:00.0] = %s\n", EXTRA_DEFAULT, hex);
		answer_at("ap.conf", "us", FAKE_DISK, "UTC", REPO, extra);
		at("ap.conf", p, sizeof(p));
		memset(&app, 0, sizeof(app));
		ok = ok && answer_parse(p, &ans) == 0;
		ok = ok && appliance_approvals(&ans, sys, ks, 1794355200,
		    &app) == 0 && app.in.nnicrec == 1 && app.in.nrom == 1 &&
		    kernels_flavor_sha(ks, "netvm", kern) == 0 &&
		    gpu_box_ident(sys, bx) == 0 &&
		    app.nicrec[0].group == 12 &&
		    app.nicrec[0].how == GPU_ROM_HOW_INSTALL &&
		    app.nicrec[0].when == 1794355200 &&
		    memcmp(app.nicrec[0].kernel, kern, 32) == 0 &&
		    memcmp(app.nicrec[0].box, bx, 32) == 0 &&
		    app.rom[0].how == GPU_ROM_HOW_INSTALL &&
		    memcmp(app.rom[0].sha, seen.sha, 32) == 0;
		/* Sealed as provision seals them, opened as the monitor. */
		memset(m, 0x6d, sizeof(m));
		at("apgpu", gd, sizeof(gd));
		ok = ok && mkdirs(gd, 0700) == 0 && (gfd = open(gd, O_RDONLY |
		    O_DIRECTORY | O_CLOEXEC)) >= 0 &&
		    (len = gpu_nic_rec_seal(m, &app.nicrec[0], nm, env,
		    sizeof(env))) != 0;
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/%s", gd, nm);
			put(p, env, len, 0600);
			ok = (len = gpu_rom_rec_seal(m, &app.rom[0], nm, env,
			    sizeof(env))) != 0;
		}
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/%s", gd, nm);
			put(p, env, len, 0600);
		}
		ok = ok && gpu_rom_id_read(sys, "0000:59:00.0", &nid) == 0 &&
		    gpu_nic_rec_read(gfd, m, &nid, &nr) == 0 &&
		    memcmp(&nr.id, &app.nicrec[0].id, sizeof(nr.id)) == 0 &&
		    nr.group == 12 && nr.how == GPU_ROM_HOW_INSTALL &&
		    gpu_rom_rec_read(gfd, m, &nid, &rr) == 0 &&
		    rr.how == GPU_ROM_HOW_INSTALL &&
		    gpu_rom_judge(0, &rr, &seen, NULL) == GPU_ROM_APPROVED;
		/* The boot's apply: the box held as the hold holds it. */
		ok = ok && appliance_devs(sys, &db) == 0;
		for (g = 0; ok && g < db.ng; g++)
			if (strcmp(db.fn[db.g[g].fi].addr, "0000:59:00.0") == 0)
				break;
		if (ok && g < db.ng) {
			db.fn[db.g[g].fi].held = 1;
			ok = mon_nicm_apply(&db, g, &nid, 0, &nr, kern, bx,
			    &why) == 1 && dev_box_is_here(&db, g);
		} else
			ok = 0;
		if (ok)
			dev_box_free(&db);
		if (gfd >= 0)
			(void)close(gfd);
		answer_free(&ans);
	}
	if (ok)
		PASS();
	else
		FAILM("a record not made, not sealed, or not applied");

	TEST("approvals refused: another card, ROM, address or a shared group");
	{
		static const char *const	 bad[] = {
			"nic_allow[0000:59:00.0] = 8086:15f3:8086:0001\n",
			"nic_allow[0000:5a:00.0] = 8086:15f3:8086:0000\n",
			"nic_allow[0000:59:00.0] = 8086:15f3:8086:0000\n"
			    "rom_approve[0000:59:00.0] = 00000000000000000000"
			    "00000000000000000000000000000000000000000000\n",
			"rom_approve[0000:00:02.0] = 00000000000000000000"
			    "00000000000000000000000000000000000000000000\n",
			/* Not askable: an excluded GPU's, a NIC not allowed. */
			"rom_approve[0000:01:00.0] = ",
			"rom_approve[0000:59:00.0] = ",
		};
		struct install_answer	 ans;
		struct appliance	 app;
		char			 sys[512], ks[600], extra[600];

		dev_sys("apsys", 0, sys, sizeof(sys));
		at("rel/" APPLIANCE_KERNELS_NAME, ks, sizeof(ks));
		for (i = 0, ok = 1; ok && i < sizeof(bad) / sizeof(bad[0]);
		    i++) {
			struct gpu_rom_rec	 rd;
			char			 rh[65], line[200];
			size_t			 x;

			/* The ROM's own digest: refused for what it is. */
			(void)snprintf(line, sizeof(line), "0000:%s:00.0",
			    i == 4 ? "01" : "59");
			ok = appliance_rom_read(sys, line, &rd) == 0;
			for (x = 0; x < 32; x++)
				(void)snprintf(rh + 2 * x, 3, "%02x",
				    rd.sha[x]);
			(void)snprintf(line, sizeof(line), "%s%s", bad[i],
			    i >= 4 ? rh : "");
			if (i >= 4)
				(void)strlcat(line, "\n", sizeof(line));
			(void)snprintf(extra, sizeof(extra), "%s%s",
			    EXTRA_DEFAULT, line);
			answer_at("ap.conf", "us", FAKE_DISK, "UTC", REPO,
			    extra);
			at("ap.conf", p, sizeof(p));
			memset(&app, 0, sizeof(app));
			ok = answer_parse(p, &ans) == 0 &&
			    caught_approvals(&ans, sys, ks, &app) != 0;
			answer_free(&ans);
		}
		dev_sys("apsys2", 1, sys, sizeof(sys));
		(void)snprintf(extra, sizeof(extra), "%s%s", EXTRA_DEFAULT,
		    "nic_allow[0000:59:00.0] = 8086:15f3:8086:0000\n");
		answer_at("ap.conf", "us", FAKE_DISK, "UTC", REPO, extra);
		at("ap.conf", p, sizeof(p));
		memset(&app, 0, sizeof(app));
		ok = ok && answer_parse(p, &ans) == 0 && caught_approvals(&ans,
		    sys, ks, &app) != 0 && app.in.nnicrec == 0;
		answer_free(&ans);
	}
	if (ok)
		PASS();
	else
		FAILM("a plan another box's was taken");

	/*
	 * An update keeps the approvals: a record sealed for net VM kernel A,
	 * sealed again for B, opens holding under B, not under A; its card,
	 * address, group, box and how kept; one already B's, or another box's,
	 * left.
	 */
	TEST("update: this box's NIC record sealed again for the new kernel");
	{
		struct gpu_nic_rec	 r0, r1, got;
		struct upgrade_nic	 un[UPGRADE_NICS_MAX];
		uint8_t			 m[KEYS_MASTER_LEN];
		uint8_t			 ka[32], kb[32];
		uint8_t			 env[KEYS_BLOB_OVERHEAD +
					     GPU_NIC_REC_LEN];
		char			 gd[400], sy[400], sv[400], sn[400];
		char			 sd[600];
		char			 nm[KEYS_BLOB_NAME_LEN + 1];
		size_t			 len, nu = 99;
		int			 gfd = -1, o1;

		memset(m, 0x4e, sizeof(m));
		memset(ka, 0xaa, sizeof(ka));
		memset(kb, 0xbb, sizeof(kb));
		memset(&r0, 0, sizeof(r0));
		(void)strlcpy(r0.id.addr, "0000:59:00.0", sizeof(r0.id.addr));
		r0.id.vendor = 0x8086;
		r0.id.device = 0x15f3;
		r0.id.subvendor = 0x8086;
		r0.group = 12;
		memcpy(r0.kernel, ka, sizeof(ka));
		memset(r0.box, 0x5e, sizeof(r0.box));
		r0.when = 1794355200;
		r0.how = GPU_ROM_HOW_INSTALL;
		at("upnic", gd, sizeof(gd));
		/* The card on the box: its interface and its driver. */
		at("upnicsys", sy, sizeof(sy));
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0",
		    sy);
		ok = mkdirs(sd, 0755) == 0;
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0"
		    "/net/enp89s0", sy);
		ok = ok && mkdirs(sd, 0755) == 0;
		/* Two netdevs: the first by name, whatever readdir's order. */
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0"
		    "/net/eth9", sy);
		ok = ok && mkdirs(sd, 0755) == 0;
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0"
		    "/driver", sy);
		ok = ok && symlink("../../../bus/pci/drivers/igc", sd) == 0;
		/* Held by vfio-pci, no netdev: address and ids alone. */
		at("upnicvfio", sv, sizeof(sv));
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0",
		    sv);
		ok = ok && mkdirs(sd, 0755) == 0;
		(void)snprintf(sd, sizeof(sd), "%s/bus/pci/devices/0000:59:00.0"
		    "/driver", sv);
		ok = ok && symlink("../../../bus/pci/drivers/vfio-pci", sd) == 0;
		/* Not on this box's bus at all: the same. */
		at("upnicnone", sn, sizeof(sn));
		ok = ok && mkdirs(gd, 0700) == 0 && (gfd = open(gd, O_RDONLY |
		    O_DIRECTORY | O_CLOEXEC)) >= 0 &&
		    (len = gpu_nic_rec_seal(m, &r0, nm, env, sizeof(env))) != 0;
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/%s", gd, nm);
			put(p, env, len, 0600);
		}
		/* Another box's record (a disk moved): left as it is. */
		r1 = r0;
		(void)strlcpy(r1.id.addr, "0000:5a:00.0", sizeof(r1.id.addr));
		memset(r1.box, 0x77, sizeof(r1.box));
		ok = ok && (len = gpu_nic_rec_seal(m, &r1, nm, env,
		    sizeof(env))) != 0;
		if (ok) {
			(void)snprintf(p, sizeof(p), "%s/%s", gd, nm);
			put(p, env, len, 0600);
		}
		/* Its stdout caught: the update says nothing of a kept one. */
		(void)fflush(stdout);
		o1 = dup(STDOUT_FILENO);
		at("upnic.out", q, sizeof(q));
		{
			int	cf = open(q, O_WRONLY | O_CREAT | O_TRUNC |
			    O_CLOEXEC, 0600);

			if (cf >= 0) {
				(void)dup2(cf, STDOUT_FILENO);
				(void)close(cf);
			}
		}
		ok = ok && upgrade_nic_reseal(gfd, m, kb, r0.box, sy, un,
		    UPGRADE_NICS_MAX, &nu) == 0 && nu == 1 &&
		    strcmp(un[0].label, "0000:59:00.0 8086:15f3 enp89s0 igc") ==
		    0 &&
		    upgrade_nic_put(gfd, un, nu) == 0;
		(void)fflush(stdout);
		if (o1 >= 0) {
			(void)dup2(o1, STDOUT_FILENO);
			(void)close(o1);
		}
		{
			size_t	 sl;
			uint8_t	*said = slurp(q, &sl);

			ok = ok && said != NULL && sl == 0;
			free(said);
		}
		ok = ok && gpu_nic_rec_read(gfd, m, &r0.id, &got) == 0 &&
		    gpu_nic_rec_holds(&got, &r0.id, 12, kb, r0.box) ==
		    GPU_NIC_REC_HOLDS &&
		    gpu_nic_rec_holds(&got, &r0.id, 12, ka, r0.box) ==
		    GPU_NIC_REC_KERNEL && got.how == GPU_ROM_HOW_INSTALL &&
		    got.when == r0.when && got.group == 12;
		/* Already B's: nothing to write. */
		ok = ok && upgrade_nic_reseal(gfd, m, kb, r0.box, sy, un,
		    UPGRADE_NICS_MAX, &nu) == 0 && nu == 0 &&
		    gpu_nic_rec_read(gfd, m, &r1.id, &got) == 0 &&
		    memcmp(got.kernel, ka, sizeof(ka)) == 0;
		/* Its label with no netdev, held or gone: as F5 names it. */
		ok = ok && upgrade_nic_reseal(gfd, m, ka, r0.box, sv, un,
		    UPGRADE_NICS_MAX, &nu) == 0 && nu == 1 &&
		    strcmp(un[0].label, "0000:59:00.0 8086:15f3") == 0 &&
		    upgrade_nic_reseal(gfd, m, ka, r0.box, sn, un,
		    UPGRADE_NICS_MAX, &nu) == 0 && nu == 1 &&
		    strcmp(un[0].label, "0000:59:00.0 8086:15f3") == 0;
		if (gfd >= 0)
			(void)close(gfd);
	}
	if (ok)
		PASS();
	else
		FAILM("the record not sealed again, or not for B alone");
}

/* mkkeys -r's header, and a release or image the installer refuses. */
static void
release_refused(struct built *b)
{
	struct pw	 pw;
	char		 buf[8192], p[600];
	size_t		 i, n;
	int		 ok;

	/* The version and date given to mkkeys -r, in the signed header. */
	TEST("mkkeys -r signs the version and date it is given");
	{
		struct keys_image_hdr	 h;
		uint8_t			*s;

		at("rel/" APPLIANCE_IMAGE, p, sizeof(p));
		ok = (s = slurp(p, &n)) != NULL &&
		    n > KEYS_IMAGE_PREFIX_LEN &&
		    keys_image_hdr_decode(s + KEYS_SIG_LEN, &h) == 0 &&
		    h.version == REL_VERSION && h.date == REL_DATE;
		free(s);
	}
	if (ok)
		PASS();
	else
		FAILM("the header does not say what mkkeys was given");

	/*
	 * make release and make install-media leave the check of
	 * release/VERSION to mkkeys: it refuses what is not a number in its
	 * field (or a.b.c, the version), and writes nothing.
	 */
	TEST("mkkeys -r refuses a version or date it cannot read");
	{
		static const char *const	bad[] = {
			"SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION= SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=' 1' SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=-1 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=1x SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=4294967296 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=1 SWM_IMAGE_DATE=-1",
			"SWM_IMAGE_VERSION=0.1 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0.0.1.0 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0.256.0 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0.0.256 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=65536.0.0 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0..1 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0.-0.1 SWM_IMAGE_DATE=1",
			"SWM_IMAGE_VERSION=0.0.1x SWM_IMAGE_DATE=1",
		};
		int				wrote;

		ok = mkkeys_r("mkr", "SWM_IMAGE_VERSION=4294967295 "
		    "SWM_IMAGE_DATE=1", &wrote) == 0 && wrote;
		for (i = 0; ok && i < sizeof(bad) / sizeof(bad[0]); i++) {
			ok = mkkeys_r("mkr", bad[i], &wrote) == 2 && !wrote;
			if (!ok)
				printf("\n    taken: %s", bad[i]);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("mkkeys took a value it should refuse, or not the top one");

	/* release/VERSION's a.b.c, packed: 0.0.1 is the 1 already out. */
	TEST("mkkeys -r packs a.b.c into the header's version");
	{
		static const struct {
			const char	*env;
			uint32_t	 want;
		} vers[] = {
			{ "SWM_IMAGE_VERSION=0.0.1 SWM_IMAGE_DATE=1", 1 },
			{ "SWM_IMAGE_VERSION=1.2.3 SWM_IMAGE_DATE=1", 0x010203 },
			{ "SWM_IMAGE_VERSION=65535.255.255 SWM_IMAGE_DATE=1",
			    UINT32_MAX },
		};
		struct keys_image_hdr		 h;
		uint8_t				*s;
		int				 wrote;

		ok = 1;
		for (i = 0; ok && i < sizeof(vers) / sizeof(vers[0]); i++) {
			at("mkr/" APPLIANCE_IMAGE, p, sizeof(p));
			ok = mkkeys_r("mkr", vers[i].env, &wrote) == 0 &&
			    wrote && (s = slurp(p, &n)) != NULL;
			if (ok) {
				ok = n > KEYS_IMAGE_PREFIX_LEN &&
				    keys_image_hdr_decode(s + KEYS_SIG_LEN,
				    &h) == 0 && h.version == vers[i].want;
				free(s);
			}
			if (!ok)
				printf("\n    wrong: %s", vers[i].env);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("mkkeys did not pack a.b.c as keys.h says");

	TEST("a release with a part missing or wrong is refused");
	ok = 1;
	{
		/* Each part: gone, put wrong, a link to the good one, huge. */
		enum { GONE, PUT, LINK, HUGE };
		static const struct {
			const char	*file;
			int		 how;
			const char	*content;
			size_t		 len;
			mode_t		 mode;
			const char	*want;
		} bad[] = {
			{ APPLIANCE_STUB, GONE, NULL, 0, 0, "stub is not there" },
			{ APPLIANCE_STUB, PUT, "", 0, 0644, "stub is not there" },
			{ APPLIANCE_STUB, LINK, NULL, 0, 0, "stub is not there" },
			{ APPLIANCE_STUB, HUGE, NULL, KEYS_BOOT_BLOB_MAX + 1,
			    0644, "stub is not there" },
			{ APPLIANCE_REPO_NAME "/x86_64-repodata", GONE, NULL,
			    0, 0, "worlds' repo" },
			{ APPLIANCE_REPO_NAME "/x86_64-repodata", LINK, NULL,
			    0, 0, "worlds' repo" },
			{ APPLIANCE_IMAGE, PUT, "short", 5, 0644,
			    APPLIANCE_IMAGE },
			{ APPLIANCE_IMAGE, LINK, NULL, 0, 0, APPLIANCE_IMAGE },
			{ APPLIANCE_IMAGE, HUGE, NULL, KEYS_BOOT_BLOB_MAX + 1,
			    0644, APPLIANCE_IMAGE },
		};

		char	rd[256], good[600];
		int	fd;

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			release_at("rbad", 0);
			at("rbad", rd, sizeof(rd));
			(void)snprintf(p, sizeof(p), "%s/%s", rd, bad[i].file);
			(void)unlink(p);
			(void)snprintf(good, sizeof(good), "%s/rel/%s", dir,
			    bad[i].file);
			if (bad[i].how == PUT)
				put(p, bad[i].content, bad[i].len,
				    bad[i].mode);
			else if (bad[i].how == LINK && symlink(good, p) != 0)
				err(1, "symlink %s", p);
			else if (bad[i].how == HUGE && ((fd = open(p, O_WRONLY |
			    O_CREAT | O_EXCL, bad[i].mode)) < 0 ||
			    ftruncate(fd, (off_t)bad[i].len) != 0 ||
			    close(fd) != 0))
				err(1, "%s", p);
			b->release = "rbad";
			if (caught(build, b, buf, sizeof(buf)) == 0 ||
			    strstr(buf, bad[i].want) == NULL) {
				printf("\n    leg %zu: %s", i, buf);
				ok = 0;
			}
			unbuild(b);
		}
		b->release = "rel";
	}
	if (ok)
		PASS();
	else
		FAILM("a bad release was taken, or for another reason");

	TEST("an image not signed by the release key: refused, no root");
	release_at("relbad", 1);
	passwords_at("pw", 0600, 0);
	b->release = "relbad";
	ok = caught(build, b, buf, sizeof(buf)) == 0;
	pw.b = b;
	pw.file = "pw";
	pw.batch = 1;
	ok = ok && caught(pw_read, &pw, buf, sizeof(buf)) == 0 &&
	    caught(check_in, &b->app.in, buf, sizeof(buf)) != 0 &&
	    strstr(buf, "not signed by release key") != NULL;
	unbuild(b);
	b->release = "rel";
	if (ok)
		PASS();
	else
		FAILM(buf);
}

/*
 * The answer made into the lay-down: slots, images, configs, the ESP's
 * size, the plan and its scripts; then the passwords file bound to it.
 */
static void
lay_down(struct built *b)
{
	struct pw	 pw;
	char		 buf[8192], p[600], q[600], *conf;
	size_t		 i, n;
	int		 ok, j;

	b->answer = "a.conf";
	(void)caught(build, b, buf, sizeof(buf));
	TEST("three worlds: four slots, five images and three stores, filled");
	{
		static const int		home[BASE_IMAGES] = {
		    0, 1, 0, 1, 0 };

		ok = b->app.nslot == 4 && b->app.in.nworld == 3 &&
		    b->app.in.nimage == BASE_IMAGES + BASE_STORES &&
		    b->app.world[0].nslot == 2 &&
		    b->app.world[0].home && b->app.world[1].home &&
		    !b->app.world[2].home;
		/*
		 * Every image named anew: random hex and nothing else, so no
		 * world's name and no count, and no two alike.
		 */
		for (i = 0; ok && i < BASE_IMAGES; i++) {
			ok = label_is_new(b->app.image[i].label);
			for (n = 0; ok && n < i; n++)
				ok = strcmp(b->app.image[i].label,
				    b->app.image[n].label) != 0;
		}
		for (i = 0; ok && i < BASE_IMAGES; i++)
			ok = b->app.image[i].home == home[i] &&
			    b->app.image[i].fill != NULL &&
			    strcmp(b->app.image[i].fill[0], "/fill") == 0 &&
			    strcmp(b->app.image[i].fill[2],
			    home[i] ? "home" : "root") == 0;
		/*
		 * A root's fill: repo, the worlds' repo, session, its sets,
		 * its own packages (none: empty), and whether its world has a
		 * home image to mount.
		 */
		at("rel/" APPLIANCE_REPO_NAME, p, sizeof(p));
		at("rel/" APPLIANCE_KERNELS_NAME, q, sizeof(q));
		ok = ok && strcmp(b->app.image[0].fill[3], REPO) == 0 &&
		    strcmp(b->app.image[0].fill[4], p) == 0 &&
		    strcmp(b->app.image[0].fill[5], q) == 0 &&
		    strcmp(b->app.image[0].fill[6], "ab") == 0 &&
		    strcmp(b->app.image[0].fill[7], "shell,firefox") == 0 &&
		    strcmp(b->app.image[0].fill[8], "htop,mpv") == 0 &&
		    strcmp(b->app.image[0].fill[9], "home") == 0 &&
		    strcmp(b->app.image[0].fill[10], "C.UTF-8") == 0 &&
		    b->app.image[0].fill[11] == NULL &&
		    strcmp(b->app.image[4].fill[6], "orchid") == 0 &&
		    strcmp(b->app.image[4].fill[8], "") == 0 &&
		    strcmp(b->app.image[4].fill[9], "nohome") == 0 &&
		    strcmp(b->app.image[1].fill[3], "500001") == 0 &&
		    b->app.image[1].fill[4] == NULL &&
		    strcmp(b->app.in.swmdata, FAKE_DISK "p3") == 0 &&
		    strcmp(b->app.layout.swap, FAKE_DISK "p2") == 0 &&
		    strcmp(b->app.layout.esp, FAKE_DISK "p1") == 0 &&
		    b->app.diskfd == -1;
		/*
		 * Then each world's kernel store, in world order: no label,
		 * no home or share, filled from the release's kernels.
		 */
		for (i = BASE_IMAGES; ok && i < BASE_IMAGES + BASE_STORES; i++)
			ok = b->app.image[i].kernels &&
			    b->app.image[i].world == i - BASE_IMAGES &&
			    b->app.image[i].label == NULL &&
			    !b->app.image[i].home && !b->app.image[i].share &&
			    strcmp(b->app.image[i].fill[2], "kernels") == 0 &&
			    strcmp(b->app.image[i].fill[3], q) == 0 &&
			    b->app.image[i].fill[4] == NULL;
		for (i = 0; ok && i < BASE_IMAGES; i++)
			ok = !b->app.image[i].kernels;
		/* Thin: no image has a size before the lay-down. */
		for (i = 0; ok && i < BASE_IMAGES + BASE_STORES; i++)
			ok = b->app.image[i].bytes == 0;
	}
	if (ok)
		PASS();
	else
		FAILM("the worlds, slots, images or fills are wrong");

	/*
	 * A second install is a second program, as a real one is: two runs
	 * of this one with --labels, each fresh, as two installs are.  A
	 * counter or a fixed seed would name the second's images as the
	 * first's.
	 */
	TEST("a second install names every image anew");
	{
		char	one[BASE_IMAGES][2 * APPLIANCE_LABEL_BYTES + 1];
		char	two[BASE_IMAGES][2 * APPLIANCE_LABEL_BYTES + 1];

		ok = install_labels(one) == 0 && install_labels(two) == 0;
		for (i = 0; ok && i < BASE_IMAGES; i++)
			for (n = 0; ok && n < BASE_IMAGES; n++)
				ok = strcmp(one[i], two[n]) != 0;
	}
	if (ok)
		PASS();
	else
		FAILM("an image name came twice: its key would too");

	TEST("each slot's config: its world's root, home+agent or VM, tint");
	ok = 1;
	conf = b->app.conf[1];	/* marcob: A/B's slot B, A's root */
	ok = conf_label(conf, "session_image", "ab", p, sizeof(p)) == 0 &&
	    strcmp(p, b->app.image[0].label) == 0 &&
	    conf_label(conf, "session_home", "ab", p, sizeof(p)) == 0 &&
	    strcmp(p, b->app.image[1].label) == 0 &&
	    strstr(conf, "session_daemon[ab]\t= /opt/scrotwmd/scrotwmd\n") !=
	    NULL &&
	    strstr(conf, "session_uid[ab]\t= 500001\n") != NULL &&
	    strstr(conf, "session_pids_max[ab]\t= 8192\n") != NULL &&
	    strstr(conf, "bar_format\t\t= marcob:+E:+I   ") != NULL &&
	    conf_label(b->app.conf[0], "session_image", "ab", p,
	    sizeof(p)) == 0 && strcmp(p, b->app.image[0].label) == 0;
	conf = b->app.conf[3];		/* decoy: the VM */
	ok = ok && strstr(conf, "session_isolation[orchid]\t= vm\n") != NULL &&
	    strstr(conf, "session_daemon[orchid]\t= /usr/local/bin/swm-vmm\n")
	    != NULL && strstr(conf, "session_home") == NULL &&
	    conf_label(conf, "session_image", "orchid", p, sizeof(p)) == 0 &&
	    strcmp(p, b->app.image[4].label) == 0;
	/*
	 * Each slot's color tints its session only: the bar keeps the
	 * compositor's default, so no slot sets bar_color.  The color is
	 * the slot's place in its world, A's or B's, a one-slot world's A's:
	 * the decoy's says nothing of the slots before it.
	 */
	for (i = 0; ok && i < 4; i++) {
		static const char *const	tint[4] = {
		    "session_color[ab]\t= rgb:2e/8b/c0\n",
		    "session_color[ab]\t= rgb:8b/2e/2e\n",
		    "session_color[rescue]\t= rgb:2e/8b/c0\n",
		    "session_color[orchid]\t= rgb:2e/8b/c0\n" };

		ok = strcmp(b->app.host[i], "orchard") == 0 &&
		    strcmp(b->app.fstab[i],
		    "LABEL=swmdata /swmdata xfs rw,noexec,crypt\n") == 0 &&
		    strstr(b->app.conf[i], "allow_hotplug\t\t= 1\n") != NULL &&
		    (i != 2 ? strstr(b->app.conf[i], "\nnet_uplink\t\t= auto\n")
		    != NULL && strstr(b->app.conf[i], "dom0_net") == NULL :
		    strstr(b->app.conf[i], "\ndom0_net\t\t= dhcp\n") != NULL &&
		    strstr(b->app.conf[i], "net_uplink") == NULL) &&
		    strstr(b->app.conf[i], tint[i]) != NULL &&
		    strstr(b->app.conf[i], "bar_color") == NULL &&
		    (i == 2 ? strstr(b->app.conf[i],
		    "\nrescue\t\t\t= rescue\n") != NULL :
		    strstr(b->app.conf[i], "\nrescue\t") == NULL) &&
		    /* The decoy's VM disk takes no points: off, it alone. */
		    (strstr(b->app.conf[i], "\npoints\t\t\t= 0\n") != NULL) ==
		    (i == 3);
	}
	if (ok)
		PASS();
	else
		FAILM("a config is wrong");

	/*
	 * The dom0 runs no program of its own: the
	 * world is the session_default, which owns every workspace no
	 * workspace_session names, and none is laid.
	 */
	TEST("each slot spawns into its world on every workspace, not host");
	ok = 1;
	for (i = 0; ok && i < 4; i++) {
		static const char *const	world[4] = { "ab", "ab",
		    "rescue", "orchid" };
		char				 want[64];

		(void)snprintf(want, sizeof(want),
		    "session_default\t\t= %s\n", world[i]);
		ok = strstr(b->app.conf[i], want) != NULL &&
		    strstr(b->app.conf[i], "workspace_session") == NULL &&
		    strstr(b->app.conf[i], "session_default\t\t= host") == NULL;
	}
	if (ok)
		PASS();
	else
		FAILM("a slot routes a workspace to the host");

	/*
	 * A world's session fields, by default and as answered: a container's
	 * network, LANG beside TERM and process limit, no resolver bind;
	 * rescue's the defaults, no net line and the resolver bind; a VM's
	 * network alone, guest with DHCP, none without, no session_ram.
	 */
	TEST("each world's session fields, by default and as answered");
	{
		static const struct {
			const char	*extra, *ab[3], *vm;
			size_t		 mount;
		} leg[] = {
			{ EXTRA_DEFAULT, { "guest", "C.UTF-8", "8192" },
			    "guest", 0 },
			{ "network = static\naddress = 192.168.1.20/24\n"
			    "gateway = 192.168.1.1\ndns = 192.168.1.1\n"
			    "world_net[ab] = none\n"
			    "world_lang[ab] = en_US.UTF-8\n"
			    "world_pids_max[ab] = 16384\n",
			    { "none", "en_US.UTF-8", "16384" }, "none", 0 },
		};
		struct built	nb;
		char		w[4][128];
		size_t		k, s;

		ok = 1;
		for (k = 0; ok && k < sizeof(leg) / sizeof(leg[0]); k++) {
			memset(&nb, 0, sizeof(nb));
			nb.answer = "sf.conf";
			nb.release = b->release;
			nb.disk = b->disk;
			nb.disk_bytes = b->disk_bytes;
			nb.ram_bytes = b->ram_bytes;
			answer_at("sf.conf", "us", FAKE_DISK, "UTC", REPO,
			    leg[k].extra);
			ok = caught(build, &nb, buf, sizeof(buf)) == 0;
			(void)snprintf(w[0], sizeof(w[0]),
			    "session_net[ab]\t= %s\n", leg[k].ab[0]);
			(void)snprintf(w[1], sizeof(w[1]),
			    "session_env[ab]\t= LANG=%s\n", leg[k].ab[1]);
			(void)snprintf(w[2], sizeof(w[2]),
			    "session_pids_max[ab]\t= %s\n", leg[k].ab[2]);
			(void)snprintf(w[3], sizeof(w[3]),
			    "session_net[orchid]\t= %s\n", leg[k].vm);
			for (s = 0; ok && s < 2; s++)
				ok = count_of(nb.app.conf[s], w[0]) == 1 &&
				    count_of(nb.app.conf[s], w[1]) == 1 &&
				    count_of(nb.app.conf[s], w[2]) == 1 &&
				    count_of(nb.app.conf[s], "session_env[ab]"
				    "\t= TERM=foot\n") == 1 &&
				    count_of(nb.app.conf[s], "session_mount[ab]"
				    "\t= /etc/resolv.conf /etc/resolv.conf "
				    "ro\n") == leg[k].mount;
			ok = ok && strstr(nb.app.conf[2],
			    "session_net[rescue]") == NULL &&
			    count_of(nb.app.conf[2], "session_mount[rescue]\t= "
			    "/etc/resolv.conf /etc/resolv.conf ro\n") == 1 &&
			    strstr(nb.app.conf[2], "session_env[rescue]\t= "
			    "LANG=C.UTF-8\n") != NULL &&
			    strstr(nb.app.conf[2], "session_pids_max[rescue]"
			    "\t= 8192\n") != NULL &&
			    count_of(nb.app.conf[3], w[3]) == 1 &&
			    strstr(nb.app.conf[3], "session_ram") == NULL &&
			    strstr(nb.app.conf[3], "session_env") == NULL &&
			    strstr(nb.app.conf[3], "session_pids_max") == NULL;
			if (!ok)
				printf("\n    leg %zu: %s", k, buf);
			unbuild(&nb);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("a session field's line is wrong");

	/*
	 * ab's VM sessions (VMS): after ab's root, a root of each session,
	 * filled as a VM world's, nohome, its slots' (A and B switch only
	 * the boot image); each slot's config names them, with a VM's lines,
	 * a uid and a color of its own, and the session's workspaces, ab
	 * still the default, and parses (the compositor refuses two sessions
	 * on one uid).  In a sharing world the share reaches them too.
	 */
	TEST("a VM session: its image and lines in each slot, its workspaces");
	{
		static const char *const	ws[] = {
		    "workspace_session[3]\t= vm1\n",
		    "workspace_session[4]\t= vm1\n",
		    "workspace_session[5]\t= vm1\n",
		    "workspace_session[9]\t= vm1\n",
		    "workspace_session[10]\t= vm2\n",
		    "session_uid[ab]\t= 500001\n",
		    "session_uid[vm1]\t= 500002\n",
		    "session_uid[vm2]\t= 500003\n" };
		struct built	nb;
		char		cmd[1400], want[128], l[2][64];
		size_t		k, s;

		memset(&nb, 0, sizeof(nb));
		nb.answer = "vm.conf";
		nb.release = b->release;
		nb.disk = b->disk;
		nb.disk_bytes = b->disk_bytes;
		nb.ram_bytes = b->ram_bytes;
		answer_at("vm.conf", "us", FAKE_DISK, "UTC", REPO,
		    EXTRA_DEFAULT VMS "world_session_packages[vm2] = shell\n"
		    "world_session_apps[vm2] = mpv\n");
		ok = caught(build, &nb, buf, sizeof(buf)) == 0 &&
		    nb.app.in.nimage == BASE_IMAGES + 2 + BASE_STORES &&
		    nb.app.nslot == 4;
		for (k = 0; ok && k < 4; k++)
			ok = nb.app.image[k].world == 0 &&
			    nb.app.image[k].home == (k == 3) &&
			    label_is_new(nb.app.image[k].label);
		for (k = 1; ok && k < 3; k++)
			ok = strcmp(nb.app.image[k].fill[6], k == 1 ? "vm1" :
			    "vm2") == 0 && strcmp(nb.app.image[k].fill[7],
			    k == 1 ? "shell,firefox" : "shell") == 0 &&
			    strcmp(nb.app.image[k].fill[8], k == 1 ?
			    "htop,mpv" : "mpv") == 0 &&
			    strcmp(nb.app.image[k].fill[9], "nohome") == 0;
		for (s = 0; ok && s < 2; s++) {
			conf = nb.app.conf[s];
			ok = ok && conf_label(conf, "session_image", "ab",
			    l[0], sizeof(l[0])) == 0 &&
			    strcmp(l[0], nb.app.image[0].label) == 0 &&
			    conf_label(conf, "session_image", "vm1", l[0],
			    sizeof(l[0])) == 0 &&
			    strcmp(l[0], nb.app.image[1].label) == 0 &&
			    conf_label(conf, "session_image", "vm2", l[1],
			    sizeof(l[1])) == 0 &&
			    strcmp(l[1], nb.app.image[2].label) == 0 &&
			    count_of(conf, "session_isolation[vm1]\t= vm\n") ==
			    1 && count_of(conf, "session_daemon[vm2]\t= "
			    "/usr/local/bin/swm-vmm\n") == 1 &&
			    count_of(conf, "session_uid[") == 3 &&
			    count_of(conf, "session_daemon[ab]") == 1 &&
			    count_of(conf, "session_net[vm1]\t= guest\n") ==
			    1 &&
			    count_of(conf, "session_net[vm2]\t= none\n") == 1 &&
			    strstr(conf, "session_home[vm") == NULL &&
			    strstr(conf, "session_share") == NULL &&
			    strstr(conf, "session_default\t\t= ab\n") != NULL &&
			    count_of(conf, "workspace_session[") == 5;
			for (k = 0; ok && k < 3; k++) {
				static const char *const	tint[2][3] = {
				    { "rgb:2e/8b/c0", "rgb:2e/9e/6b", "rgb:8e/5b/b5" },
				    { "rgb:8b/2e/2e", "rgb:6b/8e/23", "rgb:b5/47/8e" } };

				(void)snprintf(want, sizeof(want),
				    "session_color[%s]\t= %s\n", k == 0 ? "ab" :
				    k == 1 ? "vm1" : "vm2", tint[s][k]);
				ok = count_of(conf, want) == 1 &&
				    count_of(conf, "session_color[") == 3;
			}
			for (k = 0; ok && k < sizeof(ws) / sizeof(ws[0]); k++)
				ok = count_of(conf, ws[k]) == 1;
			(void)snprintf(want, sizeof(want), "conf.vm%zu", s);
			at(want, p, sizeof(p));
			puts_to(p, conf, 0600);
			(void)snprintf(cmd, sizeof(cmd), "'%s/conf_check' '%s' "
			    "2>&1", bindir, p);
			ok = ok && system(cmd) == 0;
		}
		for (s = 2; ok && s < 4; s++)
			ok = strstr(nb.app.conf[s], "vm1") == NULL &&
			    strstr(nb.app.conf[s], "workspace_session") == NULL;
		unbuild(&nb);
		/*
		 * ab's own and vm1 in its share, as asked; vm2, not asked,
		 * never named in it; work's slots name none of them.
		 */
		answer_at("vm.conf", "us", FAKE_DISK, "UTC", REPO,
		    SHARE_EXTRA VMS "world_session_share[vm1] = yes\n");
		ok = ok && caught(build, &nb, buf, sizeof(buf)) == 0;
		for (s = 2; ok && s < 4; s++)
			ok = count_of(nb.app.conf[s], "session_share[ab]\t= "
			    "1\n") == 1 && count_of(nb.app.conf[s],
			    "session_share[vm1]\t= 1\n") == 1 &&
			    count_of(nb.app.conf[s], "session_share[vm2]") == 0;
		ok = ok && strstr(nb.app.conf[0], "vm1") == NULL;
		unbuild(&nb);
		/* vm1 alone in it: ab's world has its share, ab not in it. */
		answer_at("vm.conf", "us", FAKE_DISK, "UTC", REPO,
		    EXTRA_DEFAULT VMS "world_session_share[vm1] = yes\n");
		ok = ok && caught(build, &nb, buf, sizeof(buf)) == 0 &&
		    nb.app.world[0].share &&
		    count_of(nb.app.conf[0], "share_dir\t\t= /share\n") == 1 &&
		    count_of(nb.app.conf[0], "session_share[vm1]\t= 1\n") ==
		    1 && count_of(nb.app.conf[0], "session_share[ab]") == 0 &&
		    count_of(nb.app.conf[0], "session_share[vm2]") == 0;
		unbuild(&nb);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	/*
	 * A container session (world_session_kind): one root, its slots',
	 * filled with a home's mount point, a home of its own, its uid's,
	 * both slots
	 * naming the one home, and a container's lines; the configs parse.
	 */
	TEST("a container session: its roots, a home of its own, its lines");
	{
		struct built	nb;
		char		cmd[1400], h[2][64], ah[64];
		size_t		k, s, roots = 0, homes = 0;

		memset(&nb, 0, sizeof(nb));
		nb.answer = "ct.conf";
		nb.release = b->release;
		nb.disk = b->disk;
		nb.disk_bytes = b->disk_bytes;
		nb.ram_bytes = b->ram_bytes;
		answer_at("ct.conf", "us", FAKE_DISK, "UTC", REPO,
		    EXTRA_DEFAULT "world_session[box] = ab\n"
		    "world_session_ws[box] = 8\n"
		    "world_session_kind[box] = container\n");
		ok = caught(build, &nb, buf, sizeof(buf)) == 0;
		for (k = 0; ok && k < nb.app.in.nimage; k++) {
			if (nb.app.image[k].world != 0 ||
			    nb.app.image[k].kernels)
				continue;
			roots += !nb.app.image[k].home &&
			    strcmp(nb.app.image[k].fill[6], "box") == 0 &&
			    strcmp(nb.app.image[k].fill[9], "home") == 0;
			homes += nb.app.image[k].home &&
			    strcmp(nb.app.image[k].fill[3], "500002") == 0;
		}
		ok = ok && roots == 1 && homes == 1;
		for (s = 0; ok && s < 2; s++) {
			conf = nb.app.conf[s];
			ok = count_of(conf, "session_isolation[box]\t= "
			    "container\n") == 1 && count_of(conf,
			    "session_uid[box]\t= 500002\n") == 1 &&
			    count_of(conf, "session_daemon[box]\t= "
			    SESSION_AGENT_PATH "\n") == 1 &&
			    count_of(conf, "session_net[box]\t= guest\n") ==
			    1 &&
			    count_of(conf, "workspace_session[8]\t= box\n") ==
			    1 && conf_label(conf, "session_home", "box", h[s],
			    sizeof(h[s])) == 0 && conf_label(conf,
			    "session_home", "ab", ah, sizeof(ah)) == 0 &&
			    strcmp(h[s], ah) != 0;
			(void)snprintf(cmd, sizeof(cmd), "conf.ct%zu", s);
			at(cmd, p, sizeof(p));
			puts_to(p, conf, 0600);
			(void)snprintf(cmd, sizeof(cmd), "'%s/conf_check' '%s' "
			    "2>&1", bindir, p);
			ok = ok && system(cmd) == 0;
		}
		ok = ok && strcmp(h[0], h[1]) == 0;
		unbuild(&nb);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

#ifdef APPLIANCE_RELEASE_PK_IS_TEST
	/* Built with the TEST key: the verifier's probes. */
	TEST("the TEST key's build lays the verifier's probes, as the stick");
	ok = 1;
	for (i = 0; ok && i < b->app.nslot; i++)
		ok = strstr(b->app.conf[i], "boot_log\t\t= 1\n") != NULL &&
		    strstr(b->app.conf[i], "bind[probe]\t\t= MOD+Shift+F9\n") !=
		    NULL &&
		    strstr(b->app.conf[i],
		    "bind[netprobe]\t\t= MOD+Shift+F10\n") != NULL &&
		    strstr(b->app.conf[i],
		    "bind[webprobe]\t\t= MOD+Shift+F11\n") != NULL &&
		    strstr(b->app.conf[i], "bind[wiki]\t\t= MOD+Shift+F12\n") !=
		    NULL &&
		    strstr(b->app.conf[i], "date -u +%Y%m%dT%HZ >> "
		    "\"$HOME/travel.log\"") != NULL &&
		    strstr(b->app.conf[i], "bind[travel]\t\t= MOD+Shift+F6\n")
		    != NULL &&
		    strstr(b->app.conf[i], "> \"$HOME/mnt.probe\"; if touch "
		    "/.probe") != NULL &&
		    strstr(b->app.conf[i], "curl -s -m 3 http://10.0.2.100/") !=
		    NULL &&
		    strstr(b->app.conf[i], "-w \"%{http_code}\\n\" https://") !=
		    NULL &&
		    /* The share's probes: a sharing world's slots alone. */
		    (strstr(b->app.conf[i], "share_dir\t\t= ") != NULL) ==
		    (strstr(b->app.conf[i],
		    "bind[shareprobe]\t= MOD+Shift+F8\n") != NULL) &&
		    (strstr(b->app.conf[i], "share_dir\t\t= ") != NULL) ==
		    (strstr(b->app.conf[i],
		    "bind[chprobe]\t\t= MOD+Shift+F7\n") != NULL) &&
		    (strstr(b->app.conf[i], "share_dir\t\t= ") != NULL) ==
		    (strstr(b->app.conf[i],
		    "bind[hotprobe]\t\t= MOD+Shift+F2\n") != NULL);
	if (ok)
		PASS();
	else
		FAILM("a probe is missing or not the stick's");
#else
	/* Built with a release key: no probe, no kernel log, in any slot. */
	TEST("a release build lays none of the verifier's probes");
	{
		static const char *const	probes[] = { "boot_log",
		    "program[probe]", "bind[probe]", "netprobe", "webprobe",
		    "wiki", "probe", "program[edit]", "program[ff]" };
		size_t				k;

		ok = 1;
		n = sizeof(probes) / sizeof(probes[0]);
		for (i = 0; i < b->app.nslot; i++)
			for (k = 0; k < n; k++) {
				if (strstr(b->app.conf[i], probes[k]) == NULL)
					continue;
				printf("\n    slot %zu: %s", i, probes[k]);
				ok = 0;
			}
	}
	if (ok)
		PASS();
	else
		FAILM("a release build laid a probe down");
#endif

	TEST("each slot's config parses: its keys, its binds' key names");
	{
		char	cmd[4096], nm[32];
		size_t	off;

		off = (size_t)snprintf(cmd, sizeof(cmd), "'%s/conf_check'",
		    bindir);
		for (i = 0; i < b->app.nslot; i++) {
			(void)snprintf(nm, sizeof(nm), "conf.%zu", i);
			at(nm, p, sizeof(p));
			puts_to(p, b->app.conf[i], 0600);
			off += (size_t)snprintf(cmd + off, sizeof(cmd) - off,
			    " '%s'", p);
		}
		(void)snprintf(cmd + off, sizeof(cmd) - off, " 2>&1");
		ok = system(cmd) == 0;
		/* And it refuses: a config with a key it does not know. */
		at("conf.bad", p, sizeof(p));
		(void)snprintf(buf, sizeof(buf), "%sbogus_key\t\t= 1\n",
		    b->app.conf[0]);
		puts_to(p, buf, 0600);
		(void)snprintf(cmd, sizeof(cmd), "'%s/conf_check' '%s' "
		    ">/dev/null 2>&1", bindir, p);
		ok = ok && system(cmd) != 0;
	}
	if (ok)
		PASS();
	else
		FAILM("the parser refused a slot's config, or took a bad one");

	/*
	 * The keys are spectrwm's: no app on a letter, and the lock key,
	 * MOD+Shift+Delete, the default's alone.  The proof's apps are
	 * TEST-key probes on the F-row, each only when its set brings it.
	 */
	TEST("the keys are spectrwm's; the proof's apps on its probe keys");
	/* The terminal and the bar by the screen's density (fill_font_px). */
	(void)snprintf(p, sizeof(p), "program[term]\t\t= foot -o "
	    "font=Terminus:style=Bold:pixelsize=%d\n", fill_font_px("/sys"));
	(void)snprintf(q, sizeof(q), "bar_font\t\t= Terminus:style=Bold:"
	    "pixelsize=%d\n", fill_font_px("/sys"));
	ok = strstr(b->app.conf[2], p) != NULL &&
	    strstr(b->app.conf[2], q) != NULL;
	for (i = 0; i < b->app.nslot; i++)
		ok = ok && strstr(b->app.conf[i], "MOD+Shift+g\n") == NULL &&
		    strstr(b->app.conf[i], "MOD+Shift+f\n") == NULL &&
		    strstr(b->app.conf[i], "MOD+Shift+c\n") == NULL &&
		    strstr(b->app.conf[i], "program[cr]") == NULL &&
		    strstr(b->app.conf[i], "Delete") == NULL;
#ifdef APPLIANCE_RELEASE_PK_IS_TEST
	ok = ok &&
	    strstr(b->app.conf[0], "program[ff]\t\t= firefox\n"
	    "bind[ff]\t\t= MOD+Shift+F4\n") != NULL &&
	    strstr(b->app.conf[0], "program[edit]\t\t= gvim\n"
	    "bind[edit]\t\t= MOD+Shift+F3\n") != NULL &&
	    strstr(b->app.conf[2], "program[ff]") == NULL &&
	    strstr(b->app.conf[2], "program[edit]\t\t= gvim\n") != NULL;
#endif
	if (ok)
		PASS();
	else
		FAILM("a binding is wrong");

	/*
	 * Two A/B worlds, each its own share (work, given first, is world
	 * 0; no world shares with another): one share image a world, of that
	 * world, filled root's and the group's; share keys in each sharer's
	 * slot configs (they parse), naming its own session, in no other,
	 * and in none with no share.
	 */
	TEST("a share a world: its image; share keys in its configs only");
	{
		static const char	 sh[] = "share_dir\t\t= /share\n"
		    "share_gid\t\t= 510000\n";
		struct built		 s;
		const struct prov_image	*im;
		char			 cmd[1400], want[64];
		int			 seen[2] = { 0, 0 };

		memset(&s, 0, sizeof(s));
		s.answer = "s.conf";
		s.release = "rel";
		s.disk = FAKE_DISK;
		s.disk_bytes = 64 * GIB;
		s.ram_bytes = 4 * GIB;
		answer_at("s.conf", "us", FAKE_DISK, "UTC", REPO, SHARE_EXTRA);
		ok = caught(build, &s, buf, sizeof(buf)) == 0 &&
		    s.app.in.nimage == BASE_IMAGES + 4 + 4 && s.app.nslot == 6;
		for (i = 0; ok && i < s.app.in.nimage; i++) {
			im = &s.app.image[i];
			if (!im->share)
				continue;
			ok = im->world < 2 && !seen[im->world]++ && !im->home &&
			    label_is_new(im->label) &&
			    strcmp(im->fill[2], "share") == 0 &&
			    strcmp(im->fill[3], "510000") == 0 &&
			    im->fill[4] == NULL;
		}
		ok = ok && seen[0] == 1 && seen[1] == 1;
		for (i = 0; ok && i < 4; i++)
			ok = s.app.world[i].share == (i < 2);
		for (i = 0; ok && i < s.app.nslot; i++) {
			(void)snprintf(want, sizeof(want),
			    "session_share[%s]\t= 1\n", i < 2 ? "work" : "ab");
			ok = i < 4 ? strstr(s.app.conf[i], sh) != NULL &&
			    strstr(s.app.conf[i], want) != NULL &&
			    strstr(s.app.conf[i], i < 2 ? "session_share[ab]" :
			    "session_share[work]") == NULL :
			    strstr(s.app.conf[i], "share") == NULL;
		}
		for (i = 0; ok && i < b->app.nslot; i++)
			ok = strstr(b->app.conf[i], "share") == NULL;
		at("conf.share", p, sizeof(p));
		if (ok)
			puts_to(p, s.app.conf[0], 0600);
		(void)snprintf(cmd, sizeof(cmd), "'%s/conf_check' '%s' 2>&1",
		    bindir, p);
		ok = ok && system(cmd) == 0;
		unbuild(&s);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

#ifndef APPLIANCE_RELEASE_PK_IS_TEST
	/*
	 * A release build (test_appliance_release) is here for the slot
	 * configs a release lays down, and for no leg past them.
	 */
	unbuild(b);
	return;
#endif

	TEST("the ESP is sized for every slot's image: the floor, here");
	n = appliance_esp_mib(&b->app);
	/* The fixture's image is small: the floor. */
	if (n == APPLIANCE_ESP_MIN_MIB && b->app.layout.esp_mib == n)
		PASS();
	else
		FAILM("not the floor");

	TEST("a large image: the ESP grows past its floor, with room");
	{
		size_t	save = b->app.media.imagelen;

		b->app.media.imagelen = 300 * MIB;
		n = appliance_esp_mib(&b->app);
		b->app.media.imagelen = save;
		/*
		 * Four slots of 300 MiB, a quarter again, and one image more
		 * for the stamp's copy: no less, and no more than the
		 * configs, keys and keys.wrap add (a MiB).
		 */
		if (n > APPLIANCE_ESP_MIN_MIB && n >= 4 * 300 * 5 / 4 + 300 &&
		    n <= 4 * 300 * 5 / 4 + 300 + 2)
			PASS();
		else
			FAILM("out of bounds");
	}

	TEST("the plan: shred, GPT, prove, format, lay down; scripts clean");
	{
		struct appliance_disk	 d = b->app.layout;
		struct appliance_calls	 c;
		struct plan		 plan;
		struct built		 nb;
		char *const		*av, *const *fv;
		char			 p2[] = FAKE_DISK "p2";
		char			 p3[] = FAKE_DISK "p3";
		int			 planned;

		c.shred = appliance_shred;
		c.parts = appliance_parts;
		c.laydown = appliance_laydown;
		c.arg = &b->app;
		c.what = "lay";
		ok = plan_appliance(FAKE_DISK, &d, &c, &plan) == 0 &&
		    plan.n == 5;
		av = ok ? plan.step[1].argv : NULL;
		fv = ok ? plan.step[3].argv : NULL;
		/* The C steps, in order, each on the appliance. */
		ok = ok && plan.step[0].kind == STEP_CALL &&
		    plan.step[0].call == appliance_shred &&
		    plan.step[2].kind == STEP_CALL &&
		    plan.step[2].call == appliance_parts &&
		    plan.step[4].kind == STEP_CALL &&
		    plan.step[4].call == appliance_laydown &&
		    strcmp(plan.step[4].desc, "lay") == 0 &&
		    plan.step[0].arg == &b->app &&
		    plan.step[2].arg == &b->app &&
		    plan.step[4].arg == &b->app;
		/* The GPT: it writes nothing but the table. */
		ok = ok && plan.step[1].kind == STEP_CMD &&
		    plan.step[1].clean &&
		    strcmp(av[0], "sh") == 0 && strcmp(av[1], "-c") == 0 &&
		    strstr(av[2], "--wipe-partitions always") != NULL &&
		    strstr(av[2], "blkdiscard") == NULL &&
		    strstr(av[2], "mkfs") == NULL &&
		    strstr(av[2], "cryptsetup") == NULL &&
		    strcmp(av[4], FAKE_DISK) == 0 &&
		    strcmp(av[5], "1024") == 0 &&
		    strcmp(av[6], "5120") == 0 &&
		    strcmp(av[7], FAKE_DISK "p1") == 0 &&
		    strcmp(av[8], FAKE_DISK "p2") == 0 &&
		    strcmp(av[9], FAKE_DISK "p3") == 0 &&
		    strcmp(av[10], FAKE_DISK "p4") == 0 && av[11] == NULL &&
		    strstr(av[2], "name=\"" INSTALL_PART_TWIN "\"") != NULL &&
		    strstr(plan.step[1].desc, "swap") != NULL;
		/* The format: the ESP vfat, swap filled, its mapping closed. */
		ok = ok && plan.step[3].kind == STEP_CMD &&
		    plan.step[3].clean &&
		    strstr(fv[2], "mkfs.vfat") != NULL &&
		    strstr(fv[2], "trap 'udevadm settle || :; "
		    "cryptsetup close") != NULL &&
		    strstr(fv[2], "\nudevadm settle || :\n"
		    "cryptsetup close \"$m\"\ntrap - EXIT\n") != NULL &&
		    strstr(fv[2], "--keyfile-size") == NULL &&
		    strstr(fv[2], "sfdisk") == NULL &&
		    strstr(fv[2], "-n " INSTALL_LABEL_TWIN " ") != NULL &&
		    strcmp(fv[4], FAKE_DISK "p1") == 0 &&
		    strcmp(fv[5], "-") == 0 &&
		    strcmp(fv[6], FAKE_DISK "p4") == 0 &&
		    strcmp(fv[7], FAKE_DISK "p2") == 0 && fv[8] == NULL &&
		    strcmp(plan.step[3].desc,
		    "Formatting: boot, 5120 MiB swap, random fill") == 0;
		plan_free(&plan);
		/*
		 * swap_fill = no, from the answer: the GPT still makes the
		 * swap partition; the format names none to fill, and says so.
		 */
		memset(&nb, 0, sizeof(nb));
		nb.answer = "nf.conf";
		nb.release = b->release;
		nb.disk = b->disk;
		nb.disk_bytes = b->disk_bytes;
		nb.ram_bytes = b->ram_bytes;
		answer_at("nf.conf", "us", FAKE_DISK, "UTC", REPO,
		    "allow_hotplug = yes\nswap_fill = no\n");
		planned = ok && d.swap_fill &&
		    caught(build, &nb, buf, sizeof(buf)) == 0 &&
		    !nb.app.layout.swap_fill &&
		    plan_appliance(FAKE_DISK, &nb.app.layout, &c, &plan) == 0;
		av = planned ? plan.step[1].argv : NULL;
		fv = planned ? plan.step[3].argv : NULL;
		ok = planned && strcmp(av[6], "5120") == 0 &&
		    strcmp(av[8], FAKE_DISK "p2") == 0 &&
		    strcmp(fv[4], FAKE_DISK "p1") == 0 &&
		    strcmp(fv[5], "-") == 0 &&
		    strcmp(fv[6], FAKE_DISK "p4") == 0 &&
		    strcmp(fv[7], "-") == 0 && fv[8] == NULL &&
		    strcmp(plan.step[3].desc,
		    "Formatting: boot, 5120 MiB swap") == 0;
		if (planned)
			plan_free(&plan);
		unbuild(&nb);
		/* No swap: none for it, swmdata the second, the twin third. */
		d.swap_mib = 0;
		d.swap = NULL;
		d.swmdata = p2;
		d.twin = p3;
		ok = ok && plan_appliance(FAKE_DISK, &d, &c, &plan) == 0;
		av = ok ? plan.step[1].argv : NULL;
		fv = ok ? plan.step[3].argv : NULL;
		ok = ok && strcmp(av[6], "0") == 0 && strcmp(av[8], "-") == 0 &&
		    strcmp(av[9], FAKE_DISK "p2") == 0 &&
		    strcmp(av[10], FAKE_DISK "p3") == 0 &&
		    strcmp(fv[6], FAKE_DISK "p3") == 0 &&
		    strcmp(fv[7], "-") == 0 &&
		    strstr(plan.step[1].desc, "swap") == NULL &&
		    strstr(plan.step[3].desc, "swap") == NULL;
		plan_free(&plan);
	}
	if (ok)
		PASS();
	else
		FAILM("the plan's steps are wrong");

#define BK_UUID	"0b1d2e3f-4a5b-4c6d-8e7f-a0b1c2d3e4f5"
	/*
	 * A backup disk (backup_disk): the format step erases it whole and
	 * makes it one xfs of its UUID, the place's address; still five
	 * steps.  Run with stand-in tools, no swap: nothing mapped; the
	 * ESP of the volume id given (byol's), where a dom0's gives "-".
	 */
	TEST("the plan with a backup disk: erased, one xfs of its uuid");
	{
		static const char	 bu[] = BK_UUID;
		struct appliance_disk	 d = b->app.layout;
		struct appliance_calls	 c;
		struct plan		 plan;
		char *const		*fv;
		char			 fake[512], sc[512], lg[512];
		char			 cmd[4096], p2[] = FAKE_DISK "p2";
		char			 p3[] = FAKE_DISK "p3";
		char			 bk[] = "/dev/sdq", bid[sizeof(bu)];
		uint8_t			*got;
		size_t			 glen;
		const char		*m;
		int			 st;

		c.shred = appliance_shred;
		c.parts = appliance_parts;
		c.laydown = appliance_laydown;
		c.arg = &b->app;
		c.what = "lay";
		(void)snprintf(bid, sizeof(bid), "%s", bu);
		d.swap_mib = 0;
		d.swap = NULL;
		d.swmdata = p2;
		d.twin = p3;
		d.backup = bk;
		d.backup_uuid = bid;
		ok = plan_appliance(FAKE_DISK, &d, &c, &plan) == 0 &&
		    plan.n == 5;
		fv = ok ? plan.step[3].argv : NULL;
		ok = ok && strcmp(plan.step[3].desc,
		    "Formatting: boot, backup disk") == 0 &&
		    strcmp(fv[4], FAKE_DISK "p1") == 0 &&
		    strcmp(fv[5], "-") == 0 &&
		    strcmp(fv[6], FAKE_DISK "p3") == 0 &&
		    strcmp(fv[7], "-") == 0 && strcmp(fv[8], bk) == 0 &&
		    strcmp(fv[9], bu) == 0 && fv[10] == NULL;
		at("bkfake", fake, sizeof(fake));
		(void)mkdir(fake, 0755);
		at("bkformat.sh", sc, sizeof(sc));
		at("bkformat.log", lg, sizeof(lg));
		if (ok)
			puts_to(sc, fv[2], 0644);
		(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
		    "echo \"${0##*/} $*\" >> '%s'\n", lg);
		(void)snprintf(cmd, sizeof(cmd), "%s/mkfs.vfat", fake);
		puts_to(cmd, buf, 0755);
		(void)snprintf(cmd, sizeof(cmd), "%s/wipefs", fake);
		puts_to(cmd, buf, 0755);
		(void)snprintf(cmd, sizeof(cmd), "%s/mkfs.xfs", fake);
		puts_to(cmd, buf, 0755);
		(void)unlink(lg);
		(void)snprintf(cmd, sizeof(cmd), "env -i "
		    "PATH='%s:/usr/bin:/bin' sh '%s' " FAKE_DISK "p1 a1b2c3d4 "
		    FAKE_DISK "p3 - '%s' '%s' >/dev/null 2>&1", fake, sc, bk,
		    bu);
		st = ok ? system(cmd) : -1;
		got = slurp(lg, &glen);
		m = got != NULL ? (char *)got : "";
		ok = ok && st == 0 && strcmp(m, "mkfs.vfat -F 32 -i a1b2c3d4 "
		    "-n ESP " FAKE_DISK "p1\nmkfs.vfat -F 32 -n "
		    INSTALL_LABEL_TWIN " " FAKE_DISK "p3\nwipefs -a -q /dev/sdq\n"
		    "mkfs.xfs -q -f -m uuid=" BK_UUID " /dev/sdq\n") == 0;
		if (!ok)
			printf("\n    log: %s", m);
		free(got);
		if (plan.n > 0)
			plan_free(&plan);
	}
	if (ok)
		PASS();
	else
		FAILM("the backup disk not erased, or not its xfs");

	/*
	 * The format script itself, run with the arguments the plan gives
	 * it and stand-in tools on its PATH, each saying its arguments to a
	 * log, in a /dev/mapper of its own (ns_sh) where the stand-in
	 * cryptsetup makes a mapping on open, removes it on close, and says
	 * by its status whether it is there (0, or 4 as cryptsetup's).
	 * swap_fill = yes: a fill that fails is the script's failure, and
	 * its mapping is closed (the trap), udev settled first; one that
	 * succeeds is followed by udev settled -- a settle that fails is
	 * no failure -- then the close, once, cryptsetup asked for the
	 * mapping, and none is left; a close that leaves the mapping stops
	 * the step, saying so, after one more; a close that fails is the
	 * script's failure, and the trap closes again.  swap_fill = no:
	 * the ESP made, and no mapping opened.
	 */
	TEST("the format script: fills as the plan says, closes and checks");
	{
		/* keep: the close leaves the mapping and exits keep - 1. */
		static const struct {
			int	 nofill, blkrc, udevrc, keep, status, left;
			size_t	 closes;
		} leg[] = {
			{ 0, 1, 0, 0, 1, 0, 1 },	/* the fill fails */
			{ 0, 0, 0, 0, 0, 0, 1 },	/* filled, closed */
			{ 0, 0, 1, 0, 0, 0, 1 },	/* the settle fails */
			{ 0, 0, 0, 1, 1, 1, 2 },	/* a close leaves it */
			{ 0, 0, 0, 2, 1, 1, 2 },	/* a close fails */
			{ 1, 0, 0, 0, 0, 0, 0 },	/* swap_fill = no */
		};
		struct appliance_calls	 c;
		struct plan		 plan;
		struct built		 nb;
		char			 fake[512], sc[512], lg[512], ef[512];
		char			 ls[512], keep[512], esp[64], swap[64];
		char			 twin[64];
		char			 cmd[4096];
		const char		*m, *e;
		uint8_t			*got, *gerr, *gls;
		size_t			 glen, k;
		int			 st, nons = 0;

		c.shred = appliance_shred;
		c.parts = appliance_parts;
		c.laydown = appliance_laydown;
		c.arg = &b->app;
		c.what = "lay";
		memset(&nb, 0, sizeof(nb));
		nb.answer = "nf.conf";
		nb.release = b->release;
		nb.disk = b->disk;
		nb.disk_bytes = b->disk_bytes;
		nb.ram_bytes = b->ram_bytes;
		ok = caught(build, &nb, buf, sizeof(buf)) == 0;
		at("fake", fake, sizeof(fake));
		(void)mkdir(fake, 0755);
		at("format.sh", sc, sizeof(sc));
		at("format.log", lg, sizeof(lg));
		at("format.err", ef, sizeof(ef));
		at("format.ls", ls, sizeof(ls));
		at("fake/keep", keep, sizeof(keep));
		(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
		    "echo \"${0##*/} $*\" >> '%s'\n", lg);
		n = strlen(buf);
		(void)snprintf(cmd, sizeof(cmd), "%s/mkfs.vfat", fake);
		puts_to(cmd, buf, 0755);
		(void)snprintf(buf + n, sizeof(buf) - n, "case $1 in\n"
		    "open) for a; do l=$a; done; : > \"/dev/mapper/$l\" ;;\n"
		    "close) [ -e '%s' ] && exit \"$(cat '%s')\"\n"
		    "\trm \"/dev/mapper/$2\" ;;\n"
		    "status) [ -e \"/dev/mapper/$2\" ] || exit 4 ;;\n"
		    "esac\n", keep, keep);
		(void)snprintf(cmd, sizeof(cmd), "%s/cryptsetup", fake);
		puts_to(cmd, buf, 0755);
		for (k = 0; ok && k < sizeof(leg) / sizeof(leg[0]); k++) {
			ok = plan_appliance(FAKE_DISK, leg[k].nofill ?
			    &nb.app.layout : &b->app.layout, &c, &plan) == 0;
			if (ok) {
				puts_to(sc, plan.step[3].argv[2], 0644);
				(void)snprintf(esp, sizeof(esp), "%s",
				    plan.step[3].argv[4]);
				(void)snprintf(twin, sizeof(twin), "%s",
				    plan.step[3].argv[6]);
				(void)snprintf(swap, sizeof(swap), "%s",
				    plan.step[3].argv[7]);
			}
			plan_free(&plan);
			(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
			    "echo \"${0##*/} $*\" >> '%s'\nexit %d\n", lg,
			    leg[k].blkrc);
			(void)snprintf(cmd, sizeof(cmd), "%s/blkdiscard", fake);
			puts_to(cmd, buf, 0755);
			(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
			    "echo \"${0##*/} $*\" >> '%s'\nexit %d\n", lg,
			    leg[k].udevrc);
			(void)snprintf(cmd, sizeof(cmd), "%s/udevadm", fake);
			puts_to(cmd, buf, 0755);
			if (leg[k].keep) {
				(void)snprintf(cmd, sizeof(cmd), "%d\n",
				    leg[k].keep - 1);
				puts_to(keep, cmd, 0644);
			} else
				(void)unlink(keep);
			(void)unlink(lg);
			(void)snprintf(cmd, sizeof(cmd), "env -i "
			    "PATH='%s:/usr/bin:/bin' sh '%s' '%s' - '%s' '%s' "
			    ">/dev/null 2>'%s'; r=$?; "
			    "ls -A /dev/mapper > '%s'; exit $r", fake, sc, esp,
			    twin, swap, ef, ls);
			/* A /dev/mapper of its own for the stand-in's maps. */
			st = ok ? ns_sh(cmd, "swmtest", "/dev/mapper", "tmpfs",
			    MS_NOSUID | MS_NODEV, "mode=0755") : -1;
			if (st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == NS_UNSET) {
				nons = 1;
				break;
			}
			got = slurp(lg, &glen);
			gerr = slurp(ef, &glen);
			gls = slurp(ls, &glen);
			m = got != NULL ? (char *)got : "";
			e = gerr != NULL ? (char *)gerr : "";
			ok = ok && st != -1 && WIFEXITED(st) &&
			    WEXITSTATUS(st) == leg[k].status &&
			    gls != NULL && (gls[0] != '\0') == leg[k].left &&
			    strncmp(m, "mkfs.vfat ", 10) == 0 &&
			    strstr(m, FAKE_DISK "p1\n") != NULL &&
			    count_of(m, "cryptsetup close swmfill-") ==
			    leg[k].closes;
			if (leg[k].nofill)
				ok = ok && strcmp(swap, "-") == 0 &&
				    strstr(m, "cryptsetup") == NULL;
			else
				ok = ok && strcmp(swap, FAKE_DISK "p2") == 0 &&
				    strstr(m, "\ncryptsetup open ") != NULL &&
				    strstr(m, " " FAKE_DISK "p2 swmfill-") !=
				    NULL &&
				    count_of(m, "\nudevadm settle\n"
				    "cryptsetup close swmfill-") ==
				    leg[k].closes - (leg[k].keep == 1);
			/* A close that did not fail: cryptsetup asked. */
			if (!leg[k].nofill && leg[k].blkrc == 0 &&
			    leg[k].keep != 2)
				ok = ok && strstr(m, "\ncryptsetup status "
				    "swmfill-") != NULL;
			if (leg[k].keep == 1)
				ok = ok && strstr(e, "is still there after "
				    "close") != NULL;
			if (!ok)
				printf("\n    leg %zu: status %d, log: %s, "
				    "stderr: %s, left: %s", k, st, m, e,
				    gls != NULL ? (char *)gls : "(none)");
			free(got);
			free(gerr);
			free(gls);
		}
		(void)unlink(keep);
		unbuild(&nb);
		if (nons)
			SKIPM("needs root or unprivileged user namespaces");
		else if (ok)
			PASS();
		else
			FAILM("a mapping stayed, a fill was wrong, or the "
			    "status");
	}

	/* ---- the passwords ---- */
	TEST("the passwords file is taken, bound by name");
	passwords_at("pw", 0600, 0);
	pw.b = b;
	pw.file = "pw";
	pw.batch = 1;
	ok = caught(pw_read, &pw, buf, sizeof(buf)) == 0;
	for (j = 0; ok && j < 2; j++)
		ok = strcmp(b->app.world[0].slot[j].pass, passes[j]) == 0;
	ok = ok && strcmp(b->app.world[1].slot[0].pass, passes[2]) == 0 &&
	    strcmp(b->app.world[2].slot[0].pass, passes[3]) == 0 &&
	    caught(check_in, &b->app.in, buf, sizeof(buf)) == 0;
	if (ok)
		PASS();
	else
		FAILM(buf);
	unbuild(b);

	TEST("a passwords file in another order binds each by its name");
	(void)caught(build, b, buf, sizeof(buf));
	at("pwrev", p, sizeof(p));
	puts_to(p, "decoy decoy123\nrescue rescue12\nmarcob cherry12\n"
	    "marco banana12\n", 0600);
	pw.file = "pwrev";
	ok = caught(pw_read, &pw, buf, sizeof(buf)) == 0;
	for (j = 0; ok && j < 2; j++)
		ok = strcmp(b->app.world[0].slot[j].pass, passes[j]) == 0;
	ok = ok && strcmp(b->app.world[1].slot[0].pass, passes[2]) == 0 &&
	    strcmp(b->app.world[2].slot[0].pass, passes[3]) == 0;
	if (ok)
		PASS();
	else
		FAILM(buf);
	unbuild(b);

	/* No floor but one character: under 12 is said, each, and taken. */
	TEST("a short password is taken and said, no username named");
	(void)caught(build, b, buf, sizeof(buf));
	at("pwshort", p, sizeof(p));
	puts_to(p, "marco b\nmarcob cherry-orchard-12\nrescue rescue12\n"
	    "decoy decoy123\n", 0600);
	pw.file = "pwshort";
	ok = caught(pw_read, &pw, buf, sizeof(buf)) == 0 &&
	    strcmp(b->app.world[0].slot[0].pass, "b") == 0 &&
	    count_of(buf, "Weak password: under 12 characters.\n") == 3 &&
	    strstr(buf, "marco") == NULL && strstr(buf, "rescue") == NULL &&
	    strstr(buf, "decoy") == NULL;
	if (ok)
		PASS();
	else
		FAILM(buf);
	unbuild(b);

	TEST("a bad passwords file is refused, naming no username");
	ok = 1;
	{
		static const struct {
			const char	*text;
			mode_t		 mode;
			const char	*want;
		} bad[] = {
			{ "marco banana12\nmarcob cherry12\nrescue rescue12\n"
			    "decoy decoy123\n", 0644, "mode 0600" },
			{ "marco banana12\nmarcob cherry12\nrescue rescue12\n",
			    0600, "no password for login 4" },
			{ "marco banana12\nmallory x12345678\n", 0600,
			    "line 2: no world has that username" },
			{ "marco banana12\nmarco banana12\n", 0600,
			    "line 2: login 1 named again" },
			{ "marcobanana12\n", 0600, "line 1: not" },
		};

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			(void)caught(build, b, buf, sizeof(buf));
			at("pwbad", p, sizeof(p));
			puts_to(p, bad[i].text, bad[i].mode);
			pw.file = "pwbad";
			if (caught(pw_read, &pw, buf, sizeof(buf)) == 0 ||
			    strstr(buf, bad[i].want) == NULL ||
			    !secrets_none(buf)) {
				printf("\n    leg %zu: %s", i, buf);
				ok = 0;
			}
			unbuild(b);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("a bad file was taken, for another reason, or named "
		    "a user");

	TEST("--batch with no file never asks: refused");
	(void)caught(build, b, buf, sizeof(buf));
	pw.file = NULL;
	pw.batch = 1;
	if (caught(pw_read, &pw, buf, sizeof(buf)) != 0 &&
	    strstr(buf, "--batch never asks") != NULL)
		PASS();
	else
		FAILM(buf);
	unbuild(b);

	/*
	 * Asked on a terminal: an empty password first, asked
	 * again at once for the same slot, then each slot's twice.
	 */
	TEST("asked on a terminal: twice each, an empty one asked again");
	(void)caught(build, b, buf, sizeof(buf));
	{
		static const char *const	typed[] = { "",
		    "banana12", "banana12", "cherry12", "cherry12",
		    "rescue12", "rescue12", "decoy123", "decoy123" };
		static const char		want[] =
		    "Password for marco? (will not echo) \n"
		    "Password for marco? (will not echo) \n"
		    "Password for marco? (again) \n"
		    "Password for marcob? (will not echo) \n"
		    "Password for marcob? (again) \n"
		    "Password for rescue? (will not echo) \n"
		    "Password for rescue? (again) \n"
		    "Password for decoy? (will not echo) \n"
		    "Password for decoy? (again) \n";
		static struct tty_leg		tl;
		int				rc;

		tl.b = b;
		tl.typed = typed;
		tl.ntyped = sizeof(typed) / sizeof(typed[0]);
		rc = tty_passwords(&tl);
		ok = rc == 0 && strcmp(tl.out, want) == 0 &&
		    count_of(tl.err, "Password refused: 1-") == 1 &&
		    secrets_none(tl.err);
		/* The empty entry is in every string: the rest are not. */
		for (i = 1; ok && i < tl.ntyped; i++)
			ok = strstr(tl.out, typed[i]) == NULL &&
			    strstr(tl.err, typed[i]) == NULL &&
			    strstr(tl.echo, typed[i]) == NULL;
		if (!ok)
			printf("\n    exit %d; stdout:\n%s    stderr:\n%s"
			    "    echoed:\n%s\n", rc, tl.out, tl.err, tl.echo);
	}
	if (ok)
		PASS();
	else
		FAILM("a slot's password, a prompt, or what was said is wrong");
	unbuild(b);

	/*
	 * Ctrl-C at a prompt (media-init): the prompt gives nothing and the
	 * passwords are refused, the echo back on -- not a death by SIGINT,
	 * which the install could not tell from one past the disk.
	 */
	TEST("Ctrl-C at a password: refused, not killed, the echo back");
	(void)caught(build, b, buf, sizeof(buf));
	{
		static const char *const	typed[] = { "banana12",
		    E2E_TTY_INTR };
		static struct tty_leg		tl;
		int				rc;

		tl.b = b;
		tl.typed = typed;
		tl.ntyped = sizeof(typed) / sizeof(typed[0]);
		rc = tty_passwords(&tl);
		ok = rc == 2 && tl.echo_on &&
		    strstr(tl.err, "interrupted: nothing taken") != NULL &&
		    secrets_none(tl.err);
		if (!ok)
			printf("\n    exit %d, echo %s; stderr:\n%s\n", rc,
			    tl.echo_on ? "on" : "off", tl.err);
	}
	if (ok)
		PASS();
	else
		FAILM("Ctrl-C at a prompt was not a refusal");
	unbuild(b);

	TEST("a password the stub cannot type is refused before the disk");
	(void)caught(build, b, buf, sizeof(buf));
	passwords_at("pwbad", 0600, 1);
	pw.file = "pwbad";
	/* Refused as the file is read, a slot's number and no more said. */
	if (caught(pw_read, &pw, buf, sizeof(buf)) != 0 &&
	    strstr(buf, "password 4 refused: 1-") != NULL)
		PASS();
	else
		FAILM(buf);
	unbuild(b);
}

/* The layout: swap and swmdata on the disk, and a disk too small. */
static void
layout(struct built *b)
{
	char		 buf[8192], q[600];
	size_t		 i;
	int		 ok;

	TEST("swap: auto, none or sized, partition 2; swmdata after it");
	ok = 1;
	{
		static const struct {
			unsigned long long	 disk, ram;
			const char		*swap;
			unsigned long		 mib;
		} lay[] = {
			/* RAM and a tenth, rounded up to a GiB. */
			{ 64 * GIB, 4 * GIB, "auto", 5120 },
			/* No share of the disk caps it: 232 GiB, 32 GiB. */
			{ 64 * GIB, 16 * GIB, "auto", 18432 },
			{ 232 * GIB, 32 * GIB, "auto", 36864 },
			/* RAM unknown: a GiB. */
			{ 64 * GIB, 0, "auto", 1024 },
			{ 64 * GIB, 4 * GIB, "none", 0 },
			{ 64 * GIB, 4 * GIB, "2G", 2048 },
			{ 64 * GIB, 4 * GIB, "300M", 300 },
			/* The floor, asked for. */
			{ 64 * GIB, 4 * GIB, "256M", 256 },
			/* Exactly room for swmdata. */
			{ ROOM, 4 * GIB, "none", 0 },
		};

		for (i = 0; i < sizeof(lay) / sizeof(lay[0]); i++) {
			(void)snprintf(q, sizeof(q), "swap = %s\n",
			    lay[i].swap);
			answer_at("sw.conf", "us", FAKE_DISK, "UTC", REPO, q);
			b->answer = "sw.conf";
			b->disk_bytes = lay[i].disk;
			b->ram_bytes = lay[i].ram;
			if (caught(build, b, buf, sizeof(buf)) != 0 ||
			    b->app.layout.swap_mib != lay[i].mib ||
			    b->app.layout.esp_mib != APPLIANCE_ESP_MIN_MIB ||
			    strcmp(b->app.layout.esp, FAKE_DISK "p1") != 0 ||
			    (lay[i].mib != 0) != (b->app.layout.swap != NULL) ||
			    strcmp(b->app.layout.swmdata, lay[i].mib != 0 ?
			    FAKE_DISK "p3" : FAKE_DISK "p2") != 0 ||
			    strcmp(b->app.layout.twin, lay[i].mib != 0 ?
			    FAKE_DISK "p4" : FAKE_DISK "p3") != 0) {
				printf("\n    leg %zu: swap %lu MiB: %s", i,
				    b->app.layout.swap_mib, buf);
				ok = 0;
			}
			unbuild(b);
		}
	}
	if (ok)
		PASS();
	else
		FAILM("a layout is wrong");

	TEST("refused: swap under 256 MiB (the answer), a disk with no room");
	ok = 1;
	{
		static const struct {
			unsigned long long	 disk;
			const char		*swap, *want;
		} bad[] = {
			/* The answer's rule holds the floor. */
			{ 64 * GIB, "255M", "swap: less than 256M" },
			{ 1 * GIB, "none", "no room for swmdata" },
			{ ROOM - MIB, "none", "no room for swmdata" },
			{ 64 * GIB, "63G", "no room for swmdata" },
			/* auto on a disk too small for it: asks a size. */
			{ 4 * GIB, "auto", "answer smaller swap" },
		};

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			(void)snprintf(q, sizeof(q), "swap = %s\n",
			    bad[i].swap);
			answer_at("sw.conf", "us", FAKE_DISK, "UTC", REPO, q);
			b->answer = "sw.conf";
			b->disk_bytes = bad[i].disk;
			if (caught(build, b, buf, sizeof(buf)) == 0 ||
			    strstr(buf, bad[i].want) == NULL ||
			    /* No swap: nothing smaller to answer. */
			    (strcmp(bad[i].swap, "none") == 0 &&
			    strstr(buf, "smaller swap") != NULL)) {
				printf("\n    leg %zu: %s", i, buf);
				ok = 0;
			}
			unbuild(b);
		}
	}
	b->answer = "a.conf";
	b->disk_bytes = 64 * GIB;
	b->ram_bytes = 4 * GIB;
	if (ok)
		PASS();
	else
		FAILM("taken, or refused for another reason");
}

/* byol's update's versions, and its room on the disk. */
static void
byol_update(struct built *b)
{
	char		 buf[8192];
	int		 ok;

	/*
	 * byol's update's versions on the screen (fill_version_short): the
	 * version word, its commit's hex cut to 7, .dirty kept; and the box's
	 * and the stick's read once, an older stick refused in one line.
	 */
	TEST("byol update: versions short; an older stick refused, --force");
	{
		static const struct {
			const char	*v, *want;
		} vs[] = {
		    { "0.0.1+g83367b501749 2026-11-11", "0.0.1+g83367b5" },
		    { "0.0.1+g83367b501749.dirty 2026-11-11",
		      "0.0.1+g83367b5.dirty" },
		    { "0.0.1+g83367b5 2026-11-11", "0.0.1+g83367b5" },
		    { "0.0.1+g8336 2026-11-11", "0.0.1+g8336" },
		    { "0.0.1+nogit 2026-11-11", "0.0.1+nogit" },
		    { "0.0.2 2026-11-11", "0.0.2" },
		    { "0.0.2", "0.0.2" },
		    { "", "" } };
		char	tree[600], root[600], f[700], now[64], was[64];
		size_t	k;

		ok = 1;
		for (k = 0; k < sizeof(vs) / sizeof(vs[0]); k++) {
			fill_version_short(vs[k].v, now, sizeof(now));
			if (strcmp(now, vs[k].want) != 0) {
				(void)snprintf(buf, sizeof(buf), "%s: %s",
				    vs[k].v, now);
				ok = 0;
			}
		}
		at("bv-tree", tree, sizeof(tree));
		at("bv-root", root, sizeof(root));
		(void)snprintf(f, sizeof(f), "%s/" INSTALL_BYOL_TREE, root);
		ok = ok && mkdirs(tree, 0755) == 0 && mkdirs(f, 0755) == 0;
		(void)snprintf(f, sizeof(f), "%s/VERSION", tree);
		puts_to(f, "0.0.1+g7ae172bb9470 2026-11-10\n", 0644);
		(void)snprintf(f, sizeof(f), "%s/" INSTALL_BYOL_TREE "/VERSION",
		    root);
		puts_to(f, "0.0.2+g83367b501749 2026-11-11\n", 0644);
		ok = ok && caught_versions(tree, root, 0, now, was, buf,
		    sizeof(buf)) == -1 && strstr(buf, ": refused: stick "
		    "0.0.1+g7ae172b older than box 0.0.2+g83367b5; --force\n")
		    != NULL && strchr(buf, '\n')[1] == '\0' && caught_versions(tree, root, 1, now, was, buf,
		    sizeof(buf)) == 0 && buf[0] == '\0' &&
		    strcmp(now, "0.0.1+g7ae172b") == 0 &&
		    strcmp(was, "0.0.2+g83367b5") == 0;
		/* A box from before VERSION: none, and any stick taken. */
		(void)unlink(f);
		ok = ok && caught_versions(tree, root, 0, now, was, buf,
		    sizeof(buf)) == 0 && was[0] == '\0';
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	/*
	 * byol's room (install.c, before the password is asked): the ESP,
	 * the swap and 4 GiB of root, a MiB before and after; refused
	 * short of it, the root named, a smaller swap asked if any.
	 */
	TEST("byol's room: the root fits or is refused, a smaller swap asked");
	{
		const unsigned long long	need = 2 * MIB +
		    INSTALL_BYOL_ESP_MIB * MIB + INSTALL_BYOL_ROOT_MIN;
		struct room			r;

		r.swap = 1024;
		r.disk = need + 1024 * MIB;
		ok = caught(room_in, &r, buf, sizeof(buf)) == 0 &&
		    buf[0] == '\0';
		r.disk--;
		ok = ok && caught(room_in, &r, buf, sizeof(buf)) == -1 &&
		    strstr(buf, "no room for root") != NULL &&
		    strstr(buf, "answer smaller swap") != NULL;
		r.swap = 0;
		r.disk = need;
		ok = ok && caught(room_in, &r, buf, sizeof(buf)) == 0;
		r.disk = need - 1;
		ok = ok && caught(room_in, &r, buf, sizeof(buf)) == -1 &&
		    strstr(buf, "no room for root") != NULL &&
		    strstr(buf, "smaller swap") == NULL;
	}
	if (ok)
		PASS();
	else
		FAILM(buf);
}

/* The answer's refusals and the choices it makes. */
static void
answers(struct built *b)
{
	char		 buf[8192], p[600];
	size_t		 i;
	int		 ok;

	TEST("a layout the media has not, another zone: refused; de, plain "
	    "http taken");
	ok = 1;
	{
		static const struct {
			const char	*kbd, *tz, *repo, *want;
		} bad[] = {
			{ "fr", "UTC", "https://m.example/current",
			    "install media has no such layout" },
			{ "us", "Europe/Amsterdam", "https://m.example/current",
			    "runs UTC" },
		};

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			answer_at("abad.conf", bad[i].kbd, FAKE_DISK,
			    bad[i].tz, bad[i].repo, NULL);
			b->answer = "abad.conf";
			if (caught(build, b, buf, sizeof(buf)) == 0 ||
			    strstr(buf, bad[i].want) == NULL) {
				printf("\n    leg %zu: %s", i, buf);
				ok = 0;
			}
			unbuild(b);
		}
		/* A layout the media compiled: taken. */
		answer_at("abad.conf", "de", FAKE_DISK, "UTC",
		    "https://m.example/current", NULL);
		if (caught(build, b, buf, sizeof(buf)) != 0 ||
		    b->app.keymap == NULL ||
		    strstr(b->app.keymap, "/de.xkb") == NULL) {
			printf("\n    de: %s", buf);
			ok = 0;
		}
		unbuild(b);
		answer_at("abad.conf", "us", FAKE_DISK, "UTC",
		    "/srv/void-repo", NULL);
		if (caught(build, b, buf, sizeof(buf)) != 0) {
			printf("\n    a local repo: %s", buf);
			ok = 0;
		}
		unbuild(b);
		/* A LAN mirror over plain http: taken. */
		answer_at("abad.conf", "us", FAKE_DISK, "UTC",
		    "http://m.example/current", NULL);
		if (caught(build, b, buf, sizeof(buf)) != 0) {
			printf("\n    a plain-http mirror: %s", buf);
			ok = 0;
		}
		unbuild(b);
		b->answer = "a.conf";
	}
	if (ok)
		PASS();
	else
		FAILM("taken, or refused for another reason");

	/*
	 * The ESP's last files (appliance_laydown's): the layout's keymap,
	 * US too, then the stub.  A stub that fails leaves neither.
	 */
	TEST("the ESP keymap: de and us written, gone on a later failure");
	ok = 1;
	{
		static const char	*kbd[] = { "de", "us" };
		struct esp_boot		 e;
		struct stat		 sb;
		char			 esp[512], km[600], ld[600], cmd[1400];
		char			 want[64], *stub;
		char			 nostub[] = "/nonexistent/swmstub.efi";
		uint8_t			*got;
		size_t			 glen;

		at("espkm", esp, sizeof(esp));
		(void)snprintf(km, sizeof(km), "%s/" KEYS_KEYMAP_ESP, esp);
		(void)snprintf(ld, sizeof(ld), "%s/" APPLIANCE_ESP_BOOT_DIR "/"
		    APPLIANCE_ESP_LOADER, esp);
		for (i = 0; i < sizeof(kbd) / sizeof(kbd[0]); i++) {
			(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && "
			    "mkdir '%s'", esp, esp);
			answer_at("akm.conf", kbd[i], FAKE_DISK, "UTC", REPO,
			    NULL);
			b->answer = "akm.conf";
			if (system(cmd) != 0 ||
			    caught(build, b, buf, sizeof(buf)) != 0) {
				printf("\n    %s: %s", kbd[i], buf);
				ok = 0;
				unbuild(b);
				continue;
			}
			(void)snprintf(want, sizeof(want),
			    "xkb_keymap { %s };\n", kbd[i]);
			e.a = &b->app;
			e.esp = esp;
			got = NULL;
			if (caught(esp_boot, &e, buf, sizeof(buf)) != 0 ||
			    (got = slurp(km, &glen)) == NULL ||
			    glen != strlen(want) ||
			    memcmp(got, want, glen) != 0 ||
			    stat(ld, &sb) != 0) {
				printf("\n    %s: not laid: %s", kbd[i], buf);
				ok = 0;
			}
			free(got);
			/* A stub that is not there: neither file left. */
			stub = b->app.media.stub;
			b->app.media.stub = nostub;
			(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && "
			    "mkdir '%s'", esp, esp);
			if (system(cmd) != 0 ||
			    caught(esp_boot, &e, buf, sizeof(buf)) == 0 ||
			    stat(km, &sb) == 0 || stat(ld, &sb) == 0) {
				printf("\n    %s: left after a failure",
				    kbd[i]);
				ok = 0;
			}
			b->app.media.stub = stub;
			unbuild(b);
		}
		b->answer = "a.conf";
	}
	if (ok)
		PASS();
	else
		FAILM("the ESP's keymap or stub is wrong");

	TEST("no hotplug: the network stays; a static address: none");
	answer_at("ns.conf", "us", FAKE_DISK, "UTC", REPO,
	    "allow_hotplug = no\n");
	b->answer = "ns.conf";
	ok = caught(build, b, buf, sizeof(buf)) == 0;
	for (i = 0; ok && i < b->app.nslot; i++)
		ok = strstr(b->app.conf[i], "allow_hotplug") == NULL &&
		    strstr(b->app.conf[i], i != 2 ? "\nnet_uplink\t\t= auto\n" :
		    "\ndom0_net\t\t= dhcp\n") != NULL;
	unbuild(b);
	answer_at("ns.conf", "us", FAKE_DISK, "UTC", REPO,
	    "allow_hotplug = yes\nnetwork = static\n"
	    "address = 192.168.1.20/24\ngateway = 192.168.1.1\n"
	    "dns = 192.168.1.1\n");
	ok = ok && caught(build, b, buf, sizeof(buf)) == 0;
	for (i = 0; ok && i < b->app.nslot; i++)
		ok = strstr(b->app.conf[i], "allow_hotplug\t\t= 1\n") != NULL &&
		    strstr(b->app.conf[i], "dom0_net") == NULL &&
		    strstr(b->app.conf[i], "net_uplink") == NULL &&
		    strstr(b->app.conf[i], "dhcp") == NULL;
	unbuild(b);
	b->answer = "a.conf";
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("points: on by default, no line but the decoy's 0; points = no, "
	    "each slot's 0");
	answer_at("np.conf", "us", FAKE_DISK, "UTC", REPO, "points = no\n");
	b->answer = "np.conf";
	ok = caught(build, b, buf, sizeof(buf)) == 0;
	for (i = 0; ok && i < b->app.nslot; i++)
		ok = strstr(b->app.conf[i], "\npoints\t\t\t= 0\n") != NULL;
	unbuild(b);
	b->answer = "a.conf";
	ok = ok && caught(build, b, buf, sizeof(buf)) == 0;
	/* The decoy's slot, the last: its VM's disk takes none. */
	for (i = 0; ok && i < b->app.nslot; i++)
		ok = i == 3 ? strstr(b->app.conf[i], "\npoints\t\t\t= 0\n") !=
		    NULL : strstr(b->app.conf[i], "\npoints") == NULL;
	unbuild(b);
	if (ok)
		PASS();
	else
		FAILM(buf);

	/* install.c's machine_firmware: the firmware after the passwords. */
	TEST("the firmware fetched last: the disk laid out again, the ESP its");
	ok = caught(build, b, buf, sizeof(buf)) == 0;
	{
		struct appliance_target	 t;
		unsigned long		 esp0 = b->app.layout.esp_mib;

		memset(&t, 0, sizeof(t));
		t.disk = b->disk;
		t.disk_bytes = b->disk_bytes;
		t.ram_bytes = b->ram_bytes;
		t.esp = "/mnt";
		t.fill = "/fill";
		/* Past the ESP's floor (APPLIANCE_ESP_MIN_MIB), so it grows. */
		b->app.in.fw_len = APPLIANCE_ESP_MIN_MIB * MIB;
		ok = ok && appliance_layout(&b->ans, &t, &b->app) == 0 &&
		    b->app.layout.esp_mib > esp0 &&
		    b->app.layout.esp_mib == appliance_esp_mib(&b->app) &&
		    b->app.in.swmdata == b->app.layout.swmdata &&
		    b->app.layout.swmdata != NULL;
		b->app.in.fw_len = 0;
	}
	unbuild(b);
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("eight slots are taken; more than keys.wrap holds refused");
	ok = 1;
	{
		size_t	off, nw;

		for (nw = 4; nw <= 5; nw++) {
			at("cap.conf", p, sizeof(p));
			off = (size_t)snprintf(buf, sizeof(buf), "base = dom0\n"
			    "keyboard = us\ndisk = %s\ntimezone = UTC\n"
			    "hostname = orchard\nrepo = %s\n", FAKE_DISK, REPO);
			/* A/B worlds: two slots each, keys.wrap holds eight. */
			for (i = 1; i <= nw; i++)
				off += (size_t)snprintf(buf + off,
				    sizeof(buf) - off, "world[w%zu] = ab\n"
				    "world_users[w%zu] = u%zua,u%zub\n",
				    i, i, i, i);
			puts_to(p, buf, 0600);
			b->answer = "cap.conf";
			if (nw == 4)
				ok = caught(build, b, buf, sizeof(buf)) == 0 &&
				    b->app.nslot == KEYS_MAX_SLOTS &&
				    /*
				     * Root and home: no session in a share;
				     * and a kernel store a world.
				     */
				    b->app.in.nimage == 8 + 4;
			else
				ok = ok && caught(build, b, buf,
				    sizeof(buf)) != 0 &&
				    strstr(buf, "too many slots") != NULL;
			unbuild(b);
		}
	}
	b->answer = "a.conf";
	if (ok)
		PASS();
	else
		FAILM(buf);
}

/*
 * A root's own files under its fd, rescue's copies, a world's kernel
 * store (kernels_lay), and the links and caps a fill refuses.
 */
static void
root_files(struct built *b)
{
	struct files	 fl = { 0 };
	char		 buf[8192], p[600], q[600];
	size_t		 i;
	int		 ok;

	TEST("a root's own files: modes, locale, agent");
	at("fr", p, sizeof(p));
	(void)mkdir(p, 0700);
	at("fr/etc", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr/etc/fonts", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr/etc/fonts/conf.d", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr/etc/fonts/conf.d/70-no-bitmaps.conf", p, sizeof(p));
	puts_to(p, "no\n", 0644);
	/*
	 * libc-locales: C's and en_US's lines commented out, trailing space;
	 * another; the root's language's; one that starts as a language's,
	 * its charset another.
	 */
	at("fr/etc/default", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr/etc/default/libc-locales", p, sizeof(p));
	puts_to(p, "#C.UTF-8 UTF-8  \n#en_US.UTF-8 UTF-8  \n"
	    "#ja_JP.UTF-8 UTF-8\n#de_DE.UTF-8 UTF-8\n"
	    "#en_US.UTF-8 ISO-8859-1\n", 0644);
	fl.root = "fr";
	fl.home = 1;
	/*
	 * Under the umask swmtool install gives its tree, and each fill with
	 * it (the root half runs the install under a closed one).
	 */
	{
		mode_t	om = umask(022);

		ok = caught(files_in, &fl, buf, sizeof(buf)) == 0;
		(void)umask(om);
	}
	if (ok) {
		static const char *const	made[] = { "fr/.old_root",
		    "fr/home", "fr/home/ab", "fr/etc/xdg", "fr/etc/xdg/foot" };
		struct stat			ms;

		for (i = 0; ok && i < sizeof(made) / sizeof(made[0]); i++) {
			at(made[i], p, sizeof(p));
			ok = stat(p, &ms) == 0 && (ms.st_mode & 07777) == 0755;
			if (!ok)
				printf("\n    %s: not 0755", made[i]);
		}
	}
	if (ok) {
		uint8_t		*got;
		size_t		 glen;
		struct stat	 sb;
		ssize_t		 l;

		at("fr/etc/locale.conf", p, sizeof(p));
		got = slurp(p, &glen);
		ok = got != NULL &&
		    strcmp((char *)got, "LANG=en_US.UTF-8\nLC_COLLATE=C\n") == 0;
		free(got);
		/*
		 * C.UTF-8's, en_US's and the root's language's line enabled,
		 * plain; the others as they were, no other added.
		 */
		at("fr/etc/default/libc-locales", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL && strcmp((char *)got, "C.UTF-8 UTF-8\n"
		    "en_US.UTF-8 UTF-8\n#ja_JP.UTF-8 UTF-8\n"
		    "de_DE.UTF-8 UTF-8\n#en_US.UTF-8 ISO-8859-1\n") == 0;
		free(got);
		at("fr/etc/fonts/conf.d/70-yes-bitmaps.conf", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q, "../../../usr/share/fontconfig/"
		    "conf.avail/70-yes-bitmaps.conf") == 0 &&
		    absent("fr/etc/fonts/conf.d/70-no-bitmaps.conf");
		at("fr/etc/xdg/foot/foot.ini", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL &&
		    strstr((char *)got, "font=Terminus") != NULL &&
		    strstr((char *)got, "\n[colors-dark]\nbackground=000000\n")
		    != NULL;
		free(got);
		at("fr/usr/share/vim/gvimrc", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL && strstr((char *)got,
		    "set guifont=Terminus\\ Bold\\ ") != NULL;
		free(got);
		at("fr/etc/tmux.conf", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL && strstr((char *)got,
		    "set -as terminal-features \",foot*:RGB\"\n") != NULL;
		free(got);
		/* The prompt: the session's name and the directory. */
		at("fr/etc/profile.d/scrotwmos-prompt.sh", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL &&
		    strstr((char *)got, "\nPS1='ab:\\W \\$ '\n") != NULL;
		free(got);
		/* The user's own programs, ~/.local/bin, on PATH. */
		at("fr/etc/profile.d/scrotwmos-path.sh", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL && strstr((char *)got,
		    "PATH=\"$HOME/.local/bin:$PATH\"") != NULL;
		free(got);
		at("fr/etc/resolv.conf", p, sizeof(p));
		ok = ok && lstat(p, &sb) == 0 && S_ISREG(sb.st_mode) &&
		    sb.st_size == 0;
		at("fr", p, sizeof(p));
		ok = ok && stat(p, &sb) == 0 && (sb.st_mode & 07777) == 0755 &&
		    is("fr/.old_root", S_IFDIR) && is("fr/home/ab", S_IFDIR) &&
		    is("fr/share", S_IFDIR) &&
		    absent("fr/swmdata") && absent("fr/efi") &&
		    absent("fr/" APPLIANCE_REPO_DIR) &&
		    absent("fr/etc/motd") &&
		    absent("fr/etc/bash/bashrc.d/scrotwmos-rescue.sh") &&
		    absent("fr/opt");	/* the agent is a package's */
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("no home image: no home mount point; a resolver link is kept; "
	    "rescue: the disks' mount points, worlds' repo, its motd");
	at("fr2", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr2/etc", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fr2/etc/resolv.conf", p, sizeof(p));
	ok = symlink("/run/resolv.conf", p) == 0;
	fl.root = "fr2";
	fl.home = 0;
	fl.rescue = 1;
	ok = ok && caught(files_in, &fl, buf, sizeof(buf)) == 0 &&
	    absent("fr2/home") && is("fr2/etc/resolv.conf", S_IFLNK) &&
	    is("fr2/.old_root", S_IFDIR) && is("fr2/swmdata", S_IFDIR) &&
	    is("fr2/efi", S_IFDIR);
	if (ok) {
		uint8_t		*got, *want;
		size_t		 glen, wlen;
		struct stat	 sb;

		/* No libc-locales at all: made, the three languages' lines. */
		at("fr2/etc/default/libc-locales", p, sizeof(p));
		got = slurp(p, &glen);
		ok = got != NULL && strcmp((char *)got,
		    "C.UTF-8 UTF-8\nen_US.UTF-8 UTF-8\n"
		    "de_DE.UTF-8 UTF-8\n") == 0;
		free(got);
		/*
		 * The worlds' repo, copied beside rescue's swmtool (a
		 * package's), for the roots rescue makes: its index byte
		 * for byte, and no .new left beside it.
		 */
		at("fr2/" APPLIANCE_REPO_DIR "/" APPLIANCE_REPO_NAME
		    "/x86_64-repodata", p, sizeof(p));
		at("rel/" APPLIANCE_REPO_NAME "/x86_64-repodata", q,
		    sizeof(q));
		got = slurp(p, &glen);
		want = slurp(q, &wlen);
		ok = ok && got != NULL && want != NULL && glen == wlen &&
		    memcmp(got, want, glen) == 0 && stat(p, &sb) == 0 &&
		    (sb.st_mode & 07777) == 0644 &&
		    absent("fr2/" APPLIANCE_REPO_DIR "/." APPLIANCE_REPO_NAME
		    ".new");
		free(got);
		free(want);
		/*
		 * Again, a stale package planted in the copy: replaced whole,
		 * the stale one gone, nothing left beside it.
		 */
		at("fr2/" APPLIANCE_REPO_DIR "/" APPLIANCE_REPO_NAME
		    "/stale.xbps", p, sizeof(p));
		puts_to(p, "stale\n", 0644);
		ok = ok && caught(files_in, &fl, buf, sizeof(buf)) == 0 &&
		    absent("fr2/" APPLIANCE_REPO_DIR "/" APPLIANCE_REPO_NAME
		    "/stale.xbps") && is("fr2/" APPLIANCE_REPO_DIR "/"
		    APPLIANCE_REPO_NAME "/x86_64-repodata", S_IFREG) &&
		    absent("fr2/" APPLIANCE_REPO_DIR "/." APPLIANCE_REPO_NAME
		    ".new");
		/*
		 * The VM kernels, copied beside it the same way, for the
		 * worlds rescue makes: the index byte for byte.
		 */
		at("fr2/" APPLIANCE_REPO_DIR "/" APPLIANCE_KERNELS_NAME
		    "/index", p, sizeof(p));
		at("rel/" APPLIANCE_KERNELS_NAME "/index", q, sizeof(q));
		got = slurp(p, &glen);
		want = slurp(q, &wlen);
		ok = ok && got != NULL && want != NULL && glen == wlen &&
		    memcmp(got, want, glen) == 0 &&
		    absent("fr2/" APPLIANCE_REPO_DIR "/." APPLIANCE_KERNELS_NAME
		    ".new");
		free(got);
		free(want);
		/*
		 * Its motd says how to add, open and close; the bashrc.d
		 * snippet, run here with the motd's path its own, prints it.
		 */
		at("fr2/etc/motd", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL && strstr((char *)got, "swmtool add "
		    "[--repo URL] USER PKG...") != NULL &&
		    strstr((char *)got, "swmtool open [--rw] USER") != NULL &&
		    strstr((char *)got, "swmtool close USER") != NULL &&
		    strstr((char *)got, "--repo http://<host>/current") != NULL;
		at("fr2/etc/bash/bashrc.d/scrotwmos-rescue.sh", q, sizeof(q));
		(void)snprintf(buf, sizeof(buf), "sed 's|/etc/motd|%s|g' '%s' "
		    "| sh > '%s.out'", p, q, p);
		(void)strlcat(p, ".out", sizeof(p));
		want = system(buf) == 0 ? slurp(p, &wlen) : NULL;
		ok = ok && want != NULL && got != NULL && wlen == glen &&
		    memcmp(got, want, glen) == 0 && is("fr2/etc/bash/bashrc.d/"
		    "scrotwmos-rescue.sh", S_IFREG);
		free(got);
		free(want);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("rescue with no worlds' repo to copy: refused");
	at("fr3", p, sizeof(p));
	(void)mkdir(p, 0755);
	fl.root = "fr3";
	fl.home = 0;
	fl.rescue = 1;
	fl.norepo = 1;
	if (caught(files_in, &fl, buf, sizeof(buf)) != 0 &&
	    strstr(buf, "repo, beside rescue's swmtool: not copied") != NULL)
		PASS();
	else
		FAILM("taken");
	fl.norepo = 0;

	TEST("rescue with no VM kernels to copy: refused");
	fl.nokern = 1;
	if (caught(files_in, &fl, buf, sizeof(buf)) != 0 &&
	    strstr(buf, "kernels, beside rescue's swmtool: not copied") !=
	    NULL)
		PASS();
	else
		FAILM("taken");
	fl.nokern = 0;

	/* ---- a world's kernel store laid (kernels_lay) ---- */
	TEST("kernels: laid whole from the release; a leftover .new cleared");
	{
		char	ks[3][SHA256_HEX], kn[3][SHA256_HEX], cmd[2048];
		ino_t	ino[3];
		pid_t	pid;
		int	st;

		ok = kernels_fixture(dir_of("kl"), 3, 65536, 'a', ks) == 0 &&
		    kernels_fixture(dir_of("kn"), 3, 65536, 'b', kn) == 0;
		/* A run cut off before: its kernel.new, half made. */
		at("km/" KERNELS_DIR ".new", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("km/" KERNELS_DIR ".new/half.partial", p, sizeof(p));
		if (ok)
			puts_to(p, "half\n", 0644);
		ok = ok && lay("kl", "km", -1, buf, sizeof(buf)) == 0 &&
		    store_is("km", "kl", ks, 3) &&
		    absent("km/" KERNELS_DIR ".new");
		if (ok)
			PASS();
		else
			FAILM(buf);

		/*
		 * Again from a release of its index alone: every blob kept,
		 * the same file linked, none unpacked (no .zst to unpack).
		 */
		TEST("kernels: again, each blob kept, linked, not unpacked");
		for (i = 0; ok && i < 3; i++)
			ok = (ino[i] = ino_of("km", ks[i])) != 0;
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir '%s' && "
		    "cp '%s/index' '%s/index.sig' '%s'", dir_of("ki"),
		    dir_of("ki"), dir_of("kl"), dir_of("kl"), dir_of("ki"));
		ok = ok && system(cmd) == 0 &&
		    lay("ki", "km", -1, buf, sizeof(buf)) == 0 &&
		    store_is("km", "kl", ks, 3);
		for (i = 0; ok && i < 3; i++)
			ok = ino_of("km", ks[i]) == ino[i];
		if (ok)
			PASS();
		else
			FAILM(buf);

		/* A new release: two blobs shared, one new, one gone. */
		TEST("kernels: a new release, the shared kept, the old gone");
		ok = lay("kn", "km", -1, buf, sizeof(buf)) == 0 &&
		    store_is("km", "kn", kn, 3) &&
		    ino_of("km", kn[0]) == ino[1] &&
		    ino_of("km", kn[1]) == ino[2] && ino_of("km", ks[0]) == 0;
		if (ok)
			PASS();
		else
			FAILM(buf);

		/*
		 * Each refused, the store as it was (kl's again) and no .new:
		 * an index its signature does not hold, a blob that is not a
		 * zstd frame, a blob that unpacks to bytes not its name.
		 */
		TEST("kernels: refused, the store kept: sig, frame, digest");
		ok = lay("kl", "km", -1, buf, sizeof(buf)) == 0 &&
		    store_is("km", "kl", ks, 3);
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && cp -R '%s' "
		    "'%s' && echo 'kf9 1 x x' >> '%s/index'", dir_of("kb1"),
		    dir_of("kn"), dir_of("kb1"), dir_of("kb1"));
		ok = ok && system(cmd) == 0 &&
		    lay("kb1", "km", -1, buf, sizeof(buf)) != 0 &&
		    strstr(buf, "signature does not verify") != NULL &&
		    store_is("km", "kl", ks, 3) &&
		    absent("km/" KERNELS_DIR ".new");
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && cp -R '%s' "
		    "'%s' && echo garbage > '%s/%s.zst'", dir_of("kb2"),
		    dir_of("kn"), dir_of("kb2"), dir_of("kb2"), kn[2]);
		ok = ok && system(cmd) == 0 &&
		    lay("kb2", "km", -1, buf, sizeof(buf)) != 0 &&
		    strstr(buf, "not zstd frame") != NULL &&
		    store_is("km", "kl", ks, 3) &&
		    absent("km/" KERNELS_DIR ".new");
		(void)snprintf(cmd, sizeof(cmd), "rm -rf '%s' && cp -R '%s' "
		    "'%s' && cp '%s/%s.zst' '%s/%s.zst'", dir_of("kb3"),
		    dir_of("kn"), dir_of("kb3"), dir_of("kl"), ks[0],
		    dir_of("kb3"), kn[2]);
		ok = ok && system(cmd) == 0 &&
		    lay("kb3", "km", -1, buf, sizeof(buf)) != 0 &&
		    strstr(buf, "digest not index's") != NULL &&
		    store_is("km", "kl", ks, 3) &&
		    absent("km/" KERNELS_DIR ".new");
		if (ok)
			PASS();
		else
			FAILM(buf);

		/*
		 * NVIDIA's GSP archives, one a chip family: the box's card's
		 * alone laid, none without such a card; the index laid whole
		 * either way, naming the blobs the store has not.
		 */
		TEST("kernels: the box's card's GSP archive laid, the other not");
		ok = kernels_fixture(dir_of("kg"), 3, 65536, 'g', kn) == 0;
		(void)snprintf(cmd, sizeof(cmd), "sed -i -e "
		    "'s/^kf1 /gpu-fw-ga10x /' -e 's/^kf2 /gpu-fw-tu10x /' "
		    "'%s/index' && signify -S -s '%s' -m '%s/index' -x "
		    "'%s/index.sig'", dir_of("kg"), KF_SEC, dir_of("kg"),
		    dir_of("kg"));
		at("kga", p, sizeof(p));
		ok = ok && mkdir(p, 0755) == 0;
		at("kgn", p, sizeof(p));
		ok = ok && mkdir(p, 0755) == 0;
		ok = ok && system(cmd) == 0 &&
		    lay_fw("kg", "kga", "ga10x", buf, sizeof(buf)) == 0 &&
		    store_is("kga", "kg", kn, 2) && ino_of("kga", kn[2]) == 0;
		if (ok)
			PASS();
		else
			FAILM(buf);
		TEST("kernels: no card the table gives whole: no GSP archive laid");
		ok = lay_fw("kg", "kgn", NULL, buf, sizeof(buf)) == 0 &&
		    store_is("kgn", "kg", kn, 1) && ino_of("kgn", kn[1]) == 0 &&
		    ino_of("kgn", kn[2]) == 0;
		if (ok)
			PASS();
		else
			FAILM(buf);

		/* No room: refused before a blob is written, no store. */
		TEST("kernels: too little room, refused first; no store made");
		at("ksmall", p, sizeof(p));
		ok = kernels_fixture(dir_of("kbig"), 2, 1 << 20, 'a', NULL) ==
		    0 && mkdir(p, 0755) == 0;
		if (geteuid() != 0)
			SKIPM("needs root (a small tmpfs)");
		else {
			if (ok && (pid = fork()) == 0) {
				if (unshare(CLONE_NEWNS) != 0 ||
				    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE,
				    NULL) != 0 || mount("tmpfs", p, "tmpfs", 0,
				    "size=512k") != 0)
					_exit(2);
				_exit(lay("kbig", "ksmall", -1, buf,
				    sizeof(buf)) != 0 &&
				    strstr(buf, "KiB free") != NULL &&
				    absent("ksmall/" KERNELS_DIR) &&
				    absent("ksmall/" KERNELS_DIR ".new") ?
				    0 : 1);
			}
			ok = ok && pid > 0 && waitpid(pid, &st, 0) == pid &&
			    WIFEXITED(st) && WEXITSTATUS(st) == 0;
			if (ok)
				PASS();
			else
				FAILM("taken, or a store was left");
		}

		/*
		 * The store has room, the file system under its image not
		 * (a sparse image on a full swmdata): refused the same.
		 */
		TEST("kernels: swmdata without room, refused first; no store");
		at("khost", p, sizeof(p));
		ok = mkdir(dir_of("kroom"), 0755) == 0 && mkdir(p, 0755) == 0;
		if (geteuid() != 0)
			SKIPM("needs root (a small tmpfs)");
		else {
			if (ok && (pid = fork()) == 0) {
				int	img;

				if (unshare(CLONE_NEWNS) != 0 ||
				    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE,
				    NULL) != 0 || mount("tmpfs", p, "tmpfs", 0,
				    "size=512k") != 0 ||
				    (img = open(dir_of("khost/img"), O_RDWR |
				    O_CREAT | O_CLOEXEC, 0600)) < 0)
					_exit(2);
				_exit(lay("kbig", "kroom", img, buf,
				    sizeof(buf)) != 0 &&
				    strstr(buf, "kernels: swmdata: ") != NULL &&
				    absent("kroom/" KERNELS_DIR) &&
				    absent("kroom/" KERNELS_DIR ".new") ?
				    0 : 1);
			}
			ok = ok && pid > 0 && waitpid(pid, &st, 0) == pid &&
			    WIFEXITED(st) && WEXITSTATUS(st) == 0;
			if (ok)
				PASS();
			else
				FAILM("taken, or a store was left");
		}
	}

	TEST("the locale files: a link, a FIFO, over the cap -- refused");
	ok = 1;
	{
		/* Each root: which file is planted, and as what. */
		enum { LINK, FIFO, HUGE };
		static const struct {
			const char	*root, *file;
			int		 how;
		} bad[] = {
			{ "lx1", "etc/default/libc-locales", LINK },
			{ "lx2", "etc/default/libc-locales", FIFO },
			{ "lx3", "etc/locale.conf", FIFO },
			{ "lx4", "etc/default/libc-locales", HUGE },
		};
		char	r[256], target[600];
		int	fd;

		at("out2", target, sizeof(target));
		(void)mkdir(target, 0755);
		at("out2/lc", target, sizeof(target));
		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			at(bad[i].root, r, sizeof(r));
			(void)mkdir(r, 0755);
			(void)snprintf(p, sizeof(p), "%s/etc", r);
			(void)mkdir(p, 0755);
			(void)snprintf(p, sizeof(p), "%s/etc/default", r);
			(void)mkdir(p, 0755);
			(void)snprintf(p, sizeof(p), "%s/%s", r, bad[i].file);
			if ((bad[i].how == LINK && symlink(target, p) != 0) ||
			    (bad[i].how == FIFO && mkfifo(p, 0644) != 0))
				err(1, "%s", p);
			if (bad[i].how == HUGE && ((fd = open(p, O_WRONLY |
			    O_CREAT | O_EXCL, 0644)) < 0 ||
			    ftruncate(fd, (1 << 20) + 1) != 0 ||
			    close(fd) != 0))
				err(1, "%s", p);
			fl.root = bad[i].root;
			fl.home = 1;
			fl.rescue = 0;
			/* A FIFO must fail, not hang: the watchdog would. */
			if (caught(files_in, &fl, buf, sizeof(buf)) == 0) {
				printf("\n    leg %zu (%s): taken", i,
				    bad[i].file);
				ok = 0;
			}
		}
		/* Nothing was written through the link. */
		ok = ok && absent("out2/lc");
	}
	if (ok)
		PASS();
	else
		FAILM("a planted locale file was taken");

	TEST("a link in the image never sends a write out of it");
	ok = 1;
	{
		/*
		 * Each root: the directories it has (mk, in order), a link in
		 * it (link) to a place out of it (to), what must never appear
		 * there, and whether it is rescue's (the worlds' repo copied).
		 */
		static const struct {
			const char	*root, *mk[4], *link, *to, *never;
			int		 rescue;
		} hostile[] = {
			{ "h1", { NULL }, "etc", "out", "out/locale.conf", 0 },
			{ "h2", { "etc", NULL }, "etc/locale.conf", "out/lc",
			    "out/lc", 0 },
			{ "h3", { "etc", NULL }, "etc/xdg", "out", "out/foot",
			    0 },
			/* Where rescue's copy of the worlds' repo goes. */
			{ "h4", { "etc", "usr", "usr/local", NULL },
			    "usr/local/release", "out", "out/repo", 1 },
			{ "h5", { "etc", NULL }, "home", "out", "out/ab", 0 },
			{ "h6", { "etc", NULL }, ".old_root", "out",
			    "out/.old_root", 0 },
			{ "h7", { "etc", NULL }, "swmdata", "out", "out/x", 1 },
		};
		char	r[256], target[600];
		size_t	m;

		at("out", p, sizeof(p));
		(void)mkdir(p, 0755);
		for (i = 0; i < sizeof(hostile) / sizeof(hostile[0]); i++) {
			at(hostile[i].root, r, sizeof(r));
			(void)mkdir(r, 0755);
			for (m = 0; hostile[i].mk[m] != NULL; m++) {
				(void)snprintf(p, sizeof(p), "%s/%s", r,
				    hostile[i].mk[m]);
				(void)mkdir(p, 0755);
			}
			(void)snprintf(p, sizeof(p), "%s/%s", r,
			    hostile[i].link);
			at(hostile[i].to, target, sizeof(target));
			if (symlink(target, p) != 0)
				err(1, "symlink %s", p);
			fl.root = hostile[i].root;
			fl.home = 1;
			fl.rescue = hostile[i].rescue;
			if (caught(files_in, &fl, buf, sizeof(buf)) == 0 ||
			    !absent(hostile[i].never)) {
				printf("\n    leg %zu (%s): taken, or wrote out",
				    i, hostile[i].link);
				ok = 0;
			}
		}
		/* Nothing at all was written out. */
		at("out", p, sizeof(p));
		ok = ok && rmdir(p) == 0;
	}
	if (ok)
		PASS();
	else
		FAILM("a link was followed");
}

/* byol's root, its font size, its config and its session editor. */
static void
byol_fill(struct built *b)
{
	struct byol_fill bf;
	char		 buf[8192], p[600], q[600];
	size_t		 i;
	int		 ok;

#define BYOL_HEAD	"#!/bin/sh\nSWM_USER='marco'\nSWM_KEYBOARD='de'\n"
	TEST("byol's root: the tree, PATH, its config dir, services, getty");
	{
		static const char *const	tree[] = {
		    "bt/build/bin/swm-wl/swm-wl",
		    "bt/build/bin/scrotwmctl/scrotwmctl",
		    "bt/build/static/swmtool",
		    "bt/kernel/TREE",
		    "bt/man/swm-wl.1", "bt/man/scrotwmctl.1",
		    "bt/man/scrotwmos.7",
		    "bt/man/scrotwmos.conf.5", "bt/man/swmtool.8",
		    "bt/man/swmtool-answer.5", "bt/man/swm-vmm.8",
		    "bt/man/scrotwmd.8" };
		static const char *const	mk[] = { "bt", "bt/build",
		    "bt/build/bin", "bt/build/bin/swm-wl",
		    "bt/build/bin/scrotwmctl", "bt/build/static", "bt/kernel",
		    "bt/man", "fb", "fb/etc", "fb/etc/runit",
		    "fb/etc/runit/runsvdir", "fb/etc/runit/runsvdir/default" };
		uint8_t		*got;
		size_t		 glen;
		struct stat	 sb;
		ssize_t		 l;
		mode_t		 om;

		for (i = 0; i < sizeof(mk) / sizeof(mk[0]); i++) {
			at(mk[i], p, sizeof(p));
			(void)mkdir(p, 0755);
		}
		for (i = 0; i < sizeof(tree) / sizeof(tree[0]); i++) {
			at(tree[i], p, sizeof(p));
			puts_to(p, tree[i], 0755);
		}
		at("fb/etc/runit/runsvdir/default/agetty-tty1", p, sizeof(p));
		ok = symlink("/etc/sv/agetty-tty1", p) == 0;
		at("fb/etc/runit/runsvdir/default/agetty-tty2", p, sizeof(p));
		ok = ok && symlink("/etc/sv/agetty-tty2", p) == 0;
		om = umask(022);
		bf.root = "fb";
		bf.serial = NULL;
		ok = ok && caught(byol_in, &bf, buf, sizeof(buf)) == 0;
		(void)umask(om);
		at("fb/usr/lib/scrotwmos/build/bin/swm-wl/swm-wl", p,
		    sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strcmp((char *)got, tree[0]) == 0 &&
		    stat(p, &sb) == 0 && sb.st_uid == geteuid() &&
		    (sb.st_mode & 07777) == 0755 &&
		    is("fb/usr/lib/scrotwmos/kernel/TREE",
		    S_IFREG);
		free(got);
		at("fb/usr/local/bin/swm-wl", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q,
		    "/usr/lib/scrotwmos/build/bin/swm-wl/swm-wl") == 0 &&
		    is("fb/usr/local/bin/scrotwmctl", S_IFLNK);
		at("fb/usr/local/bin/swmtool", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q,
		    "/usr/lib/scrotwmos/build/static/swmtool") == 0 &&
		    is("fb/usr/lib/scrotwmos/build/static/swmtool", S_IFREG);
		/* Its man pages, on man's path: copies, man's index's. */
		at("fb/usr/local/share/man/man1/scrotwmctl.1", p, sizeof(p));
		got = slurp(p, &glen);
		ok = ok && got != NULL &&
		    strcmp((char *)got, "bt/man/scrotwmctl.1") == 0 &&
		    is("fb/usr/local/share/man/man5/swmtool-answer.5",
		    S_IFREG) &&
		    is("fb/usr/local/share/man/man8/scrotwmd.8", S_IFREG);
		free(got);
		/* Its config is the plan's (appliance_byol_conf): its dir. */
		ok = ok && is("fb/etc/scrotwmos", S_IFDIR) &&
		    absent("fb/etc/scrotwmos/swm-wl.conf");
		at("fb/etc/sv/swm-wl/run", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strncmp((char *)got, BYOL_HEAD,
		    sizeof(BYOL_HEAD) - 1) == 0 &&
		    strstr((char *)got, "-f /etc/scrotwmos/swm-wl.conf -j "
		    "/var/log/swm-wl.jobs > /var/log/swm-wl.log") &&
		    strstr((char *)got, "\nchvt 2\n[ -s /var/log/swm-wl.log ] "
		    "&& mv -f /var/log/swm-wl.log /var/log/swm-wl.log.0\n"
		    "exec stdbuf -oL -eL /usr/local/bin/swm-wl ") &&
		    strstr((char *)got, "openvt") == NULL &&
		    strstr((char *)got, "no user $SWM_USER") &&
		    strstr((char *)got, "\nexport LANG=en_US.UTF-8\n"
		    "cd \"$HOME\"\n") &&
		    strstr((char *)got, "WLR_RENDERER") == NULL &&
		    strstr((char *)got, "engine/*/preempt_timeout_ms; do\n"
		    "\t[ -w \"$f\" ] && echo 100 ") &&
		    stat(p, &sb) == 0 && (sb.st_mode & 07777) == 0755;
		free(got);
		at("fb/etc/runit/runsvdir/default/dhcpcd", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q, "/etc/sv/dhcpcd") == 0;
		/* Its flags: no ARP probe, no start delay, as the stick. */
		at("fb/etc/sv/dhcpcd/conf", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "\nOPTS='-M -q -A --nodelay'\n") != NULL &&
		    stat(p, &sb) == 0 && (sb.st_mode & 07777) == 0644;
		free(got);
		/* Its clock: openntpd on. */
		at("fb/etc/runit/runsvdir/default/openntpd", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q, "/etc/sv/openntpd") == 0;
		/* The power button: acpid on. */
		at("fb/etc/runit/runsvdir/default/acpid", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q, "/etc/sv/acpid") == 0;
		/* wheel is root's. */
		at("fb/etc/sudoers.d/wheel", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && glen == 25 && memcmp(got,
		    "%wheel ALL=(ALL:ALL) ALL\n", 25) == 0 &&
		    stat(p, &sb) == 0 && (sb.st_mode & 07777) == 0440;
		free(got);
		/*
		 * The host's desktop at each start by fill host, the one
		 * rule; nothing written into a session's tree.
		 */
		at("fb/etc/sv/swm-wl/run", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "px=$(swmtool fill host \"$d\") || px=18\n") != NULL &&
		    strstr((char *)got,
		    "[ -e /etc/scrotwmos/dark ] && d=dark\n") != NULL &&
		    strstr((char *)got, "CHROME_FLAGS=$(cat "
		    "/etc/scrotwmos/chromium-flags") != NULL &&
		    strstr((char *)got, "/srv/") == NULL &&
		    strstr((char *)got, "edid") == NULL;
		free(got);
		/* The power off: the compositor stopped first, its wait. */
		at("fb/etc/runit/shutdown.d/05-swm-wl.sh", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got, "\nsv -w 40 "
		    "force-stop /var/service/swm-wl\n") != NULL;
		free(got);
		/* The lock: swaylock's config, zzz's hook. */
		at("fb/etc/swaylock/config", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got, "daemonize\n") != NULL;
		free(got);
		at("fb/etc/zzz.d/suspend/10-scrotwmos-lock", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "pkill -USR1 -x swayidle") != NULL &&
		    stat(p, &sb) == 0 && (sb.st_mode & 0777) == 0755;
		free(got);
		/*
		 * The TPM's boot: the compositor
		 * under its cover and swaylock at once after one, and the
		 * seal once a boot the password opened.
		 */
		at("fb/etc/sv/swm-wl/run", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got, "grep -qw swm.tpm=1 "
		    "/proc/cmdline && export SWM_LOCKED=1\n") != NULL;
		free(got);
		at("fb/etc/scrotwmos/lock-start", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got, "grep -qw swm.tpm=1 "
		    "/proc/cmdline || exit 0\nexec swaylock "
		    "--indicator-idle-visible --ring-color ffb000\n") != NULL &&
		    stat(p, &sb) == 0 && (sb.st_mode & 0777) == 0755;
		free(got);
		at("fb/etc/sv/swm-tpm-seal/run", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "if [ ! -e /etc/swm/tpm.kek ]; then\n\t:\n"
		    "elif grep -qw swm.tpm=2 /proc/cmdline; then\n"
		    "\t/usr/local/bin/swmtool preboot tpm pending\n"
		    "elif ! grep -qw swm.tpm=1 /proc/cmdline; then\n"
		    "\t/usr/local/bin/swmtool preboot tpm seal\n"
		    "fi\nexec sv down swm-tpm-seal\n") != NULL &&
		    stat(p, &sb) == 0 && (sb.st_mode & 0777) == 0755;
		free(got);
		at("fb/etc/runit/runsvdir/default/swm-tpm-seal", p, sizeof(p));
		l = readlink(p, q, sizeof(q) - 1);
		q[l > 0 ? l : 0] = '\0';
		ok = ok && strcmp(q, "/etc/sv/swm-tpm-seal") == 0;
		/* The user's own programs, ~/.local/bin, on PATH. */
		at("fb/etc/profile.d/scrotwmos-path.sh", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "PATH=\"$HOME/.local/bin:$PATH\"") != NULL;
		free(got);
		/* A login the compositor did not start: its runtime dir. */
		at("fb/etc/profile.d/scrotwmos-runtime.sh", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got,
		    "export XDG_RUNTIME_DIR=/run/swm\n") != NULL;
		free(got);
		/* dhcpcd keeps off a session's link. */
		at("fb/etc/sv/dhcpcd/conf", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strstr((char *)got, ",swmt*,") != NULL;
		free(got);
		ok = ok &&
		    is("fb/etc/runit/runsvdir/default/swm-wl", S_IFLNK) &&
		    is("fb/etc/runit/runsvdir/default/agetty-tty1", S_IFLNK) &&
		    absent("fb/etc/runit/runsvdir/default/agetty-tty2") &&
		    is("fb/etc/sv/agetty-tty2/down", S_IFREG) &&
		    absent("fb/etc/sv/agetty-tty1/down") &&
		    absent("fb/etc/sv/swm-getty-ttyS0");
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	/*
	 * A serial console: a getty of ours on its port at its speed, Void's
	 * generic run and finish, on in the default runsvdir; with no speed,
	 * the kernel's 9600.
	 */
	TEST("byol's root: a serial console's getty, at its speed");
	{
		static const char *const	con[][3] = {
		    { "fs1", "ttyS1,57600n8", "BAUD_RATE=57600\n" },
		    { "fs2", "ttyAMA0", "BAUD_RATE=9600\n" } };
		uint8_t		*got;
		size_t		 glen;
		char		 sv[64], r[128];
		int		 pl;

		ok = 1;
		for (i = 0; ok && i < sizeof(con) / sizeof(con[0]); i++) {
			at(con[i][0], p, sizeof(p));
			ok = mkdir(p, 0755) == 0;
			bf.root = con[i][0];
			bf.serial = con[i][1];
			ok = ok && caught(byol_in, &bf, buf, sizeof(buf)) == 0;
			pl = (int)strcspn(con[i][1], ",");
			(void)snprintf(sv, sizeof(sv), "/etc/sv/swm-getty-%.*s",
			    pl, con[i][1]);
			(void)snprintf(r, sizeof(r), "%s%s/conf", con[i][0], sv);
			at(r, p, sizeof(p));
			got = ok ? slurp(p, &glen) : NULL;
			ok = got != NULL && strstr((char *)got, con[i][2]) &&
			    strstr((char *)got, "TERM_NAME=vt100\n") &&
			    strstr((char *)got, "GETTY_ARGS=\"-L\"\n");
			free(got);
			(void)snprintf(r, sizeof(r), "%s%s/run", con[i][0], sv);
			ok = ok && link_is(r, "/etc/sv/agetty-generic/run");
			(void)snprintf(r, sizeof(r), "%s%s/finish", con[i][0],
			    sv);
			ok = ok && link_is(r, "/etc/sv/agetty-generic/finish");
			(void)snprintf(r, sizeof(r),
			    "%s/etc/runit/runsvdir/default/swm-getty-%.*s",
			    con[i][0], pl, con[i][1]);
			ok = ok && link_is(r, sv);
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's root: a link in it never sends a write out");
	at("fb2", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("fb2/etc", p, sizeof(p));
	(void)mkdir(p, 0755);
	at("bout", q, sizeof(q));
	(void)mkdir(q, 0755);
	at("fb2/etc/sv", p, sizeof(p));
	bf.root = "fb2";
	ok = symlink(q, p) == 0 &&
	    caught(byol_in, &bf, buf, sizeof(buf)) != 0 &&
	    absent("bout/swm-wl");
	at("bout", q, sizeof(q));
	ok = ok && rmdir(q) == 0;
	if (ok)
		PASS();
	else
		FAILM("a link was followed");
#undef BYOL_HEAD

	TEST("fill_font_px: 18 px, 28 at 170 dpi or more, by the EDID");
	{
		char		sys[600], c[600];
		uint8_t		edid[22];
		int		a, b2, d, e;

#define FPX	"fpx/class/drm/card0-eDP-1"
		at("fpx", sys, sizeof(sys));
		at(FPX, c, sizeof(c));
		ok = mkdirs(c, 0755) == 0;
		at(FPX "/status", p, sizeof(p));
		puts_to(p, "connected\n", 0644);
		at(FPX "/modes", p, sizeof(p));
		puts_to(p, "2560x1600\n1920x1200\n", 0644);
		memset(edid, 0, sizeof(edid));
		edid[21] = 30;		/* 2560 px over 30 cm: 216 dpi */
		at(FPX "/edid", p, sizeof(p));
		put(p, edid, sizeof(edid), 0644);
		a = fill_font_px(sys);
		edid[21] = 60;		/* over 60 cm: 108 dpi */
		put(p, edid, sizeof(edid), 0644);
		b2 = fill_font_px(sys);
		edid[21] = 30;
		put(p, edid, sizeof(edid), 0644);
		at(FPX "/status", p, sizeof(p));
		puts_to(p, "disconnected\n", 0644);
		d = fill_font_px(sys);
#undef FPX
		at("fpx-none", c, sizeof(c));
		e = fill_font_px(c);
		ok = ok && a == FILL_FONT_PX_HIDPI && b2 == FILL_FONT_PX &&
		    d == FILL_FONT_PX && e == FILL_FONT_PX;
	}
	if (ok)
		PASS();
	else
		FAILM("the font size is not the screen's");

	TEST("byol's config: each session's lines at byol's paths, the share, "
	    "the keyboard's language");
	{
		static const char *const	want[] = {
		    "session_default\t\t= host\n"
		    "natural_scroll\t\t= 1\n"
		    "autorun\t\t\t= ws[-1]:swayidle -w timeout 300 swaylock\n"
		    "autorun\t\t\t= ws[-1]:/etc/scrotwmos/lock-start\n",
		    "session_isolation[dev-a]\t= container\n",
		    "session_rootfs[dev-a]\t= /srv/dev-a\n",
		    "session_uid[dev-a]\t= 500001\n",
		    "session_net[dev-a]\t= guest\n",
		    "session_daemon[dev-a]\t= " SESSION_AGENT_PATH "\n",
		    "session_mount[dev-a]\t= /var/lib/scrotwmos/home/dev-a "
		    "/home/dev-a rw\n",
		    "session_env[dev-a]\t= HOME=/home/dev-a\n",
		    "session_env[dev-a]\t= LANG=C.UTF-8\n",
		    "session_pids_max[dev-a]\t= 8192\n",
		    "session_share[dev-a]\t= 1\n",
		    "workspace_session[3]\t= dev-a\n",
		    "workspace_session[4]\t= dev-a\n",
		    "session_isolation[dev-b]\t= vm\n",
		    "session_disk[dev-b]\t= /var/lib/scrotwmos/vm/dev-b.img\n",
		    "session_uid[dev-b]\t= 500002\n",
		    "session_net[dev-b]\t= none\n",
		    "session_daemon[dev-b]\t= "
		    "/usr/lib/scrotwmos/build/vmm/swm-vmm\n",
		    "workspace_session[5]\t= dev-b\n",
		    "share_dir\t\t= /share\n", "share_gid\t\t= 510000\n" };
		static const char *const	never[] = { "session_image",
		    "session_home", "session_share[dev-b]", "dev-b.img /home",
		    "workspace_session[1]", "workspace_session[2]",
		    "byol_peers" };
		struct install_answer	 ans;
		char			*bconf, line[1400];

		ok = (bconf = byol_sessions_conf(&ans)) != NULL;
		for (i = 0; ok && i < sizeof(want) / sizeof(want[0]); i++)
			if (count_of(bconf, want[i]) != 1) {
				(void)snprintf(buf, sizeof(buf), "not once: %s",
				    want[i]);
				ok = 0;
			}
		for (i = 0; ok && i < sizeof(never) / sizeof(never[0]); i++)
			if (strstr(bconf, never[i]) != NULL) {
				(void)snprintf(buf, sizeof(buf), "there: %s",
				    never[i]);
				ok = 0;
			}
		/* Each its own color, A's first two. */
		if (ok) {
			(void)snprintf(line, sizeof(line), "session_color[dev-a]"
			    "\t= %s\nsession_net[dev-a]", appliance_color(0, 0));
			ok = strstr(bconf, line) != NULL;
			(void)snprintf(line, sizeof(line), "session_color[dev-b]"
			    "\t= %s\n", appliance_color(0, 1));
			ok = ok && strstr(bconf, line) != NULL;
			if (!ok)
				(void)snprintf(buf, sizeof(buf), "the colors");
		}
		if (ok) {
			at("byol-sessions.conf", p, sizeof(p));
			puts_to(p, bconf, 0600);
			(void)snprintf(line, sizeof(line),
			    "'%s/conf_check' '%s' 2>&1", bindir, p);
			ok = system(line) == 0;
			(void)snprintf(buf, sizeof(buf),
			    "conf_check refused it");
		}
		/* A container's language the keyboard's: de's de_DE. */
		if (ok) {
			free(ans.keyboard);
			if ((ans.keyboard = strdup("de")) == NULL)
				err(1, "strdup");
			free(bconf);
			ok = (bconf = appliance_byol_conf(&ans)) != NULL &&
			    count_of(bconf, "session_env[dev-a]\t= "
			    "LANG=de_DE.UTF-8\n") == 1;
			(void)snprintf(buf, sizeof(buf), "de's language");
		}
		if (bconf != NULL) {
			free(bconf);
			answer_free(&ans);
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's shapes: a session lists them, each a disposable VM on a "
	    "disk of its own, the config taken");
	{
		static const char *const	want[] = {
		    "session_disposable[dev-a]\t= viewer\n",
		    "session_disposable[dev-a]\t= browser\n",
		    "session_class[viewer]\t= disposable\n"
		    "session_isolation[viewer]\t= vm\n"
		    "session_disk[viewer]\t= /var/lib/scrotwmos/vm/viewer.img\n"
		    "session_net[viewer]\t= none\n"
		    "session_daemon[viewer]\t= "
		    "/usr/lib/scrotwmos/build/vmm/swm-vmm\n"
		    "program[viewer]\t= gvim -f\n"
		    "session_program[viewer]\t= viewer\n",
		    "session_net[browser]\t= full\n",
		    "session_gpu[browser]\t= graphics\n",
		    "program[browser]\t= chromium\n" };
		static const char *const	never[] = {
		    "session_uid[viewer]", "session_uid[browser]",
		    "session_color[viewer]",
		    "session_disposable[dev-b]", "workspace_session[6]" };
		struct install_answer	 ans;
		char			*bconf = NULL, line[1400];

		at("byol-shapes.plan", p, sizeof(p));
		puts_to(p, "base = byol\nkeyboard = us\n"
		    "disk = /dev/sdz\ntimezone = UTC\nuser = u\n"
		    "password_hash = " HASH "\n"
		    "session[dev-a] = container\nsession_ws[dev-a] = 3-4\n"
		    "session_disposables[dev-a] = viewer,browser\n"
		    "shape_program[browser] = chromium\n"
		    "session[dev-b] = vm\nsession_ws[dev-b] = 5\n", 0600);
		ok = answer_parse(p, &ans) == 0 &&
		    (bconf = appliance_byol_conf(&ans)) != NULL;
		(void)snprintf(buf, sizeof(buf), "not parsed or no config");
		for (i = 0; ok && i < sizeof(want) / sizeof(want[0]); i++)
			if (count_of(bconf, want[i]) != 1) {
				(void)snprintf(buf, sizeof(buf), "not once: %s",
				    want[i]);
				ok = 0;
			}
		for (i = 0; ok && i < sizeof(never) / sizeof(never[0]); i++)
			if (strstr(bconf, never[i]) != NULL) {
				(void)snprintf(buf, sizeof(buf), "there: %s",
				    never[i]);
				ok = 0;
			}
		if (ok) {
			at("byol-shapes.conf", p, sizeof(p));
			puts_to(p, bconf, 0600);
			(void)snprintf(line, sizeof(line),
			    "'%s/conf_check' '%s' 2>&1", bindir, p);
			ok = system(line) == 0;
			(void)snprintf(buf, sizeof(buf),
			    "conf_check refused it");
		}
		/*
		 * swmtool session's add: a session's list, and the lines of a
		 * shape new to the box (plan_disposables' got), as the
		 * install's.
		 */
		if (ok) {
			struct install_session	 x;
			struct install_shape	 g[INSTALL_SHAPES];
			char			*one;
			int			 u;

			memset(&x, 0, sizeof(x));
			memset(g, 0, sizeof(g));
			x.name = (char *)"dev-c";
			x.kind = (char *)"vm";
			x.ws = (char *)"6";
			x.net = (char *)"guest";
			x.share = (char *)"no";
			x.disposables = (char *)"viewer";
			g[0].name = (char *)"viewer";
			g[0].program = (char *)"mupdf";
			ok = (one = byol_session_add(strdup("modkey\t\t\t= "
			    "Mod4\n"), &x, g, "C.UTF-8", &u)) != NULL &&
			    count_of(one, "session_disposable[dev-c]\t= "
			    "viewer\n") == 1 &&
			    count_of(one, "session_class[viewer]\t= "
			    "disposable\n") == 1 &&
			    count_of(one, "session_disk[viewer]\t= "
			    "/var/lib/scrotwmos/vm/viewer.img\n") == 1 &&
			    count_of(one, "program[viewer]\t= mupdf\n") == 1 &&
			    count_of(one, "[browser]") == 0;
			free(one);
			(void)snprintf(buf, sizeof(buf), "an add's shape");
		}
		free(bconf);
		answer_free(&ans);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's session editor: a name, workspaces, room refused as the "
	    "install refuses them");
	{
		struct install_answer	 ans;
		struct install_session	 x;
		const char		*w;
		char			*bconf, xn[8];
		int			 u, k;

		ok = (bconf = byol_sessions_conf(&ans)) != NULL;
		(void)snprintf(buf, sizeof(buf), "a name");
		ok = ok && (w = byol_session_bad(bconf, "dev-a", 0)) != NULL &&
		    strcmp(w, "taken") == 0 &&
		    byol_session_bad(bconf, "host", 0) != NULL &&
		    byol_session_bad(bconf, "Dev", 0) != NULL &&
		    byol_session_bad(bconf, "dev", 0) == NULL &&
		    (w = byol_session_bad(bconf, "add", 0)) != NULL &&
		    strcmp(w, "taken") == 0 &&
		    byol_session_bad(bconf, "dev-c", 0) == NULL;
		if (ok)
			(void)snprintf(buf, sizeof(buf), "workspaces");
		ok = ok && (w = byol_session_bad(bconf, NULL,
		    answer_ws("4"))) != NULL && strcmp(w, "taken") == 0 &&
		    (w = byol_session_bad(bconf, NULL,
		    answer_ws("1-2,6-10"))) != NULL &&
		    strcmp(w, "leaves no workspace for host") == 0 &&
		    byol_session_bad(bconf, NULL, answer_ws("6-9")) == NULL &&
		    byol_session_bad(bconf, NULL, 0) == NULL;
		memset(&x, 0, sizeof(x));
		x.name = xn;
		x.ws = (char *)"";
		x.net = (char *)"none";
		x.kind = (char *)"vm";
		x.share = (char *)"no";
		for (k = 0; ok && k < INSTALL_BYOL_SESSIONS_MAX - 2; k++) {
			(void)snprintf(xn, sizeof(xn), "x%d", k);
			ok = (bconf = byol_session_add(bconf, &x, NULL,
			    "C.UTF-8", &u)) != NULL && u == k + 2;
		}
		if (ok)
			(void)snprintf(buf, sizeof(buf), "room");
		ok = ok && (w = byol_session_bad(bconf, NULL, 0)) != NULL &&
		    strcmp(w, "full") == 0;
		if (bconf != NULL) {
			free(bconf);
			answer_free(&ans);
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's session editor: add, change, remove, each line in place, "
	    "a uid never given twice");
	{
		static const char *const	added[] = {
		    "session_isolation[dev-c]\t= container\n",
		    "session_rootfs[dev-c]\t= /srv/dev-c\n",
		    "session_uid[dev-c]\t= 500003\n",
		    "session_net[dev-c]\t= full\n",
		    "session_env[dev-c]\t= LANG=de_DE.UTF-8\n",
		    "session_mount[dev-c]\t= /var/lib/scrotwmos/home/dev-c "
		    "/home/dev-c rw\n",
		    "workspace_session[6]\t= dev-c\n",
		    "workspace_session[7]\t= dev-c\n",
		    "# session_uid_top\t\t= 2\n",
		    "share_dir\t\t= /share\n" };
		struct install_answer	 ans;
		struct install_session	 s;
		char			*bconf, *was = NULL, line[1400];
		int			 u = -1;

		ok = (bconf = byol_sessions_conf(&ans)) != NULL &&
		    (was = strdup(bconf)) != NULL;
		memset(&s, 0, sizeof(s));
		s.name = (char *)"dev-c";
		s.ws = (char *)"6-7";
		s.net = (char *)"full";
		s.kind = (char *)"container";
		s.share = (char *)"no";
		ok = ok && (bconf = byol_session_add(bconf, &s, NULL,
		    "de_DE.UTF-8", &u)) != NULL && u == 2 &&
		    strncmp(bconf, was, strlen(was)) == 0;
		(void)snprintf(buf, sizeof(buf), "added: the old lines first");
		for (i = 0; ok && i < sizeof(added) / sizeof(added[0]); i++)
			if (count_of(bconf, added[i]) != 1) {
				(void)snprintf(buf, sizeof(buf), "not once: %s",
				    added[i]);
				ok = 0;
			}
		/* The next color, A's third; a config the compositor takes. */
		if (ok) {
			(void)snprintf(line, sizeof(line), "session_color[dev-c]"
			    "\t= %s\n", appliance_color(0, 2));
			ok = strstr(bconf, line) != NULL;
			(void)snprintf(buf, sizeof(buf), "dev-c's color");
		}
		if (ok) {
			at("byol-edit.conf", p, sizeof(p));
			puts_to(p, bconf, 0600);
			(void)snprintf(line, sizeof(line),
			    "'%s/conf_check' '%s' 2>&1", bindir, p);
			ok = system(line) == 0;
			(void)snprintf(buf, sizeof(buf),
			    "conf_check refused it");
		}
		/* Its network changed in place; shares in and out. */
		if (ok) {
			ok = (bconf = byol_session_set(bconf, "dev-c", "network",
			    "none")) != NULL &&
			    count_of(bconf, "session_net[dev-c]\t= none\n") == 1 &&
			    count_of(bconf, "session_net[dev-c]") == 1 &&
			    (bconf = byol_session_set(bconf, "dev-b", "share",
			    "yes")) != NULL &&
			    count_of(bconf, "session_share[dev-b]\t= 1\n") == 1 &&
			    count_of(bconf, "share_dir") == 1 &&
			    (bconf = byol_session_set(bconf, "dev-a", "share",
			    "no")) != NULL &&
			    count_of(bconf, "session_share[dev-a]") == 0 &&
			    count_of(bconf, "session_share[dev-b]") == 1;
			(void)snprintf(buf, sizeof(buf), "network or share");
		}
		/* dev-a gone, every line and workspace; the rest as they were. */
		if (ok) {
			ok = (bconf = byol_session_del(bconf, "dev-a")) != NULL &&
			    strstr(bconf, "[dev-a]") == NULL &&
			    strstr(bconf, "= dev-a\n") == NULL &&
			    count_of(bconf, "session_isolation[") == 2 &&
			    count_of(bconf, "workspace_session[5]\t= dev-b\n") ==
			    1 && count_of(bconf, "workspace_session[") == 3 &&
			    count_of(bconf, "# session_uid_top\t\t= 2\n") == 1 &&
			    count_of(bconf, "session_default\t\t= host\n") == 1;
			(void)snprintf(buf, sizeof(buf), "dev-a not removed");
		}
		/* A new one: a uid past every one given, dev-a's color free. */
		if (ok) {
			s.name = (char *)"dev-d";
			s.ws = (char *)"3";
			s.kind = (char *)"vm";
			ok = (bconf = byol_session_add(bconf, &s, NULL,
			    "C.UTF-8", &u)) != NULL && u == 3 &&
			    count_of(bconf, "session_uid[dev-d]\t= 500004\n") ==
			    1 && count_of(bconf, "session_disk[dev-d]\t= "
			    "/var/lib/scrotwmos/vm/dev-d.img\n") == 1 &&
			    count_of(bconf, "session_env[dev-d]") == 0;
			(void)snprintf(line, sizeof(line), "session_color[dev-d]"
			    "\t= %s\n", appliance_color(0, 0));
			ok = ok && strstr(bconf, line) != NULL;
			(void)snprintf(buf, sizeof(buf), "dev-d: uid or color");
		}
		/* A box with none: the install's first uid. */
		free(bconf);
		if (ok) {
			ok = (bconf = strdup("modkey\t\t\t= Mod4\n")) != NULL &&
			    (bconf = byol_session_add(bconf, &s, NULL,
			    "C.UTF-8", &u)) != NULL && u == 0 && count_of(bconf,
			    "session_uid[dev-d]\t= 500001\n") == 1;
			free(bconf);
			(void)snprintf(buf, sizeof(buf), "the first uid");
		}
		free(was);
		answer_free(&ans);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's session editor: the config written in its root, the "
	    "record following, the box's keyboard read");
	{
		static const char	c0[] = "modkey\t\t\t= Mod4\n";
		static const char	c1[] = "modkey\t\t\t= Mod4\nbar_enabled"
					    "\t\t= 0\n";
		static const char	c2[] = "modkey\t\t\t= Mod4\n# mine\n";
		static const char	c3[] = "modkey\t\t\t= Mod4\n# mine\nbar_enabled"
					    "\t\t= 1\n";
		char			 hex[SHA256_HEX], kb[64], rec[200];
		char			 q2[700];
		uint8_t			*got;
		size_t			 glen;
		int			 fd = -1;

		at("bse/etc/scrotwmos", p, sizeof(p));
		ok = mkdirs(p, 0755) == 0;
		at("bse/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		puts_to(p, c0, 0644);
		sha256_hex(c0, strlen(c0), hex);
		(void)snprintf(rec, sizeof(rec), "%s  /etc/scrotwmos/swm-wl.conf"
		    "\n", hex);
		at("bse/etc/scrotwmos/generated", q2, sizeof(q2));
		puts_to(q2, rec, 0644);
		at("bse", p, sizeof(p));
		ok = ok && (fd = open(p, O_RDONLY | O_DIRECTORY)) >= 0;
		/* No service: us. */
		ok = ok && strcmp(fill_byol_keyboard(fd, kb, sizeof(kb)), "us") ==
		    0;
		(void)snprintf(buf, sizeof(buf), "no keyboard: not us");
		/* As written: the record follows the new file. */
		ok = ok && fill_byol_conf(fd, c1) == 0;
		at("bse/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strcmp((char *)got, c1) == 0;
		free(got);
		sha256_hex(c1, strlen(c1), hex);
		(void)snprintf(rec, sizeof(rec), "%s  /etc/scrotwmos/swm-wl.conf"
		    "\n", hex);
		got = ok ? slurp(q2, &glen) : NULL;
		ok = got != NULL && strcmp((char *)got, rec) == 0;
		free(got);
		if (!ok)
			(void)snprintf(buf, sizeof(buf), "as written: the record "
			    "not the new file's");
		/* Edited by hand: written, the record left (still edited). */
		if (ok) {
			puts_to(p, c2, 0644);
			ok = fill_byol_conf(fd, c3) == 0 &&
			    (got = slurp(p, &glen)) != NULL &&
			    strcmp((char *)got, c3) == 0;
			free(got);
			got = ok ? slurp(q2, &glen) : NULL;
			ok = got != NULL && strcmp((char *)got, rec) == 0;
			free(got);
			(void)snprintf(buf, sizeof(buf), "edited: the record "
			    "changed");
		}
		/* The service's keyboard. */
		if (ok) {
			at("bse/etc/sv/swm-wl", p, sizeof(p));
			ok = mkdirs(p, 0755) == 0;
			at("bse/etc/sv/swm-wl/run", p, sizeof(p));
			puts_to(p, "#!/bin/sh\nSWM_USER='u'\nSWM_KEYBOARD='de'\n",
			    0755);
			ok = ok && strcmp(fill_byol_keyboard(fd, kb, sizeof(kb)),
			    "de") == 0 && strcmp(answer_lang(kb),
			    "de_DE.UTF-8") == 0;
			(void)snprintf(buf, sizeof(buf), "the keyboard: not de");
		}
		if (fd >= 0)
			(void)close(fd);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol_here: a byol's root is byol; a dom0's, half a byol's, or "
	    "none is not");
	{
		char	r[600];

		/* A dom0's: dom0.conf, no compositor service. */
		at("bhd/etc/scrotwmos", p, sizeof(p));
		ok = mkdirs(p, 0755) == 0;
		at("bhd/etc/scrotwmos/dom0.conf", p, sizeof(p));
		puts_to(p, "modkey\t\t\t= Mod4\n", 0644);
		at("bhd", r, sizeof(r));
		ok = ok && !byol_here(r);
		(void)snprintf(buf, sizeof(buf), "a dom0's root taken for "
		    "byol");
		/* swm-wl.conf alone, no run script: not byol. */
		at("bhc/etc/scrotwmos", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("bhc/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		puts_to(p, "modkey\t\t\t= Mod4\n", 0644);
		at("bhc", r, sizeof(r));
		if (ok && byol_here(r)) {
			ok = 0;
			(void)snprintf(buf, sizeof(buf), "no run script, yet "
			    "byol");
		}
		/* A byol's: swm-wl.conf and its run script. */
		at("bhb/etc/sv/swm-wl", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("bhb/etc/sv/swm-wl/run", p, sizeof(p));
		puts_to(p, "#!/bin/sh\nSWM_USER='u'\n", 0755);
		at("bhb", r, sizeof(r));
		if (ok && byol_here(r)) {
			ok = 0;
			(void)snprintf(buf, sizeof(buf), "no config, yet byol");
		}
		at("bhb/etc/scrotwmos", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("bhb/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		puts_to(p, "modkey\t\t\t= Mod4\n", 0644);
		if (ok && !byol_here(r)) {
			ok = 0;
			(void)snprintf(buf, sizeof(buf), "a byol's root not "
			    "byol");
		}
		at("bhn", r, sizeof(r));
		if (ok && byol_here(r)) {
			ok = 0;
			(void)snprintf(buf, sizeof(buf), "no root, yet byol");
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's session editor: a removed session's kept root, disk or "
	    "home refuses its name; a failed add removes what it built");
	{
		struct install_session	 s;
		const char		*w;
		char			 out[PATH_MAX], root[600];

		at("bsk", root, sizeof(root));
		at("bsk/srv/x", p, sizeof(p));
		ok = mkdirs(p, 0755) == 0 &&
		    (w = byol_session_kept(root, "x", out, sizeof(out))) !=
		    NULL && strcmp(w, "/srv/x") == 0 &&
		    byol_session_kept(root, "y", out, sizeof(out)) == NULL;
		(void)rmdir(p);
		at("bsk/var/lib/scrotwmos/vm", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("bsk/var/lib/scrotwmos/vm/x.img", p, sizeof(p));
		puts_to(p, "", 0600);
		ok = ok && (w = byol_session_kept(root, "x", out,
		    sizeof(out))) != NULL &&
		    strcmp(w, "/var/lib/scrotwmos/vm/x.img") == 0;
		(void)unlink(p);
		at("bsk/var/lib/scrotwmos/home/x", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0 && (w = byol_session_kept(root,
		    "x", out, sizeof(out))) != NULL &&
		    strcmp(w, "/var/lib/scrotwmos/home/x") == 0;
		(void)snprintf(buf, sizeof(buf), "kept: not found");
		/* Unbuilt: a container's root and home, a VM's disk. */
		memset(&s, 0, sizeof(s));
		s.name = (char *)"x";
		s.kind = (char *)"container";
		at("bsk/srv/x/usr/bin", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0;
		at("bsk/srv/x/usr/bin/sh", p, sizeof(p));
		puts_to(p, "x", 0755);
		if (ok) {
			byol_session_unbuild(root, &s);
			ok = byol_session_kept(root, "x", out, sizeof(out)) ==
			    NULL;
			at("bsk/var/lib/scrotwmos/vm/x.img", p, sizeof(p));
			puts_to(p, "", 0600);
			s.kind = (char *)"vm";
			byol_session_unbuild(root, &s);
			ok = ok && byol_session_kept(root, "x", out,
			    sizeof(out)) == NULL && is("bsk/var/lib/scrotwmos/vm",
			    S_IFDIR);
			(void)snprintf(buf, sizeof(buf), "unbuilt: left");
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's session editor: a conf's session names checked, a running "
	    "one not changed, a refusal exits 1");
	{
		struct install_answer	 ans;
		char			 nm[64], iso[16], root[600], cg[600];
		char			 log[600], in[600], line[200];
		char			*bconf, *before = NULL;
		uint8_t			*got;
		size_t			 glen;
		int			 st;
		pid_t			 pid;
		static const struct {
			const char	*in;
			int		 rc;
			const char	*says;
		}			 run[] = {
		    { "dev-a\nremove\ndone\n", 1,
		      "SESSION dev-a: running; stop it first" },
		    { "dev-a\npackages\ndone\n", 1,
		      "SESSION dev-a: running; stop it first" },
		    { "dev-b\npackages\ndone\n", 1,
		      "RELEASE: no worlds' repo" },
		    { "add\ndone\n", 1, "RELEASE: no worlds' repo" },
		    { "done\n", 0, "SESSION '..x/y': invalid, skipped" },
		    /* Twice in one process: the first run's lock let go. */
		    { "done\ndone\n", 0, "SESSIONS" } };

		(void)snprintf(line, sizeof(line), "session_isolation[%.*s]\t= "
		    "vm\n", 70, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
		    "aaaaaaaaaaaaaaaaaaaaaaaaa");
		ok = byol_session_line("session_isolation[dev-a]\t= container\n",
		    nm, iso) == 1 && strcmp(nm, "dev-a") == 0 &&
		    strcmp(iso, "container") == 0 &&
		    byol_session_line("session_isolation[..x/y]\t= vm\n", nm,
		    iso) == -1 && byol_session_line(line, nm, iso) == -1 &&
		    byol_session_line("session_uid[dev-a]\t= 500001\n", nm,
		    iso) == 0;
		(void)snprintf(buf, sizeof(buf), "a session's line");
		/* swm-wl's cgroup of each: dev-a's populated. */
		at("bcg/dev-a", cg, sizeof(cg));
		ok = ok && mkdirs(cg, 0755) == 0;
		at("bcg/dev-a/cgroup.events", p, sizeof(p));
		puts_to(p, "populated 1\nfrozen 0\n", 0644);
		at("bcg/dev-b", cg, sizeof(cg));
		ok = ok && mkdirs(cg, 0755) == 0;
		at("bcg/dev-b/cgroup.events", p, sizeof(p));
		puts_to(p, "populated 0\nfrozen 0\n", 0644);
		at("bcg", cg, sizeof(cg));
		ok = ok && byol_session_running(cg, "dev-a") == 1 &&
		    byol_session_running(cg, "dev-b") == 0 &&
		    byol_session_running(cg, "dev-c") == 0 &&
		    byol_session_running(NULL, "dev-a") == 0;
		if (ok)
			(void)snprintf(buf, sizeof(buf), "running");
		/* The editor itself, its answers on stdin. */
		at("bse2/etc/scrotwmos", p, sizeof(p));
		ok = ok && mkdirs(p, 0755) == 0 &&
		    (bconf = byol_sessions_conf(&ans)) != NULL &&
		    asprintf(&before, "%ssession_isolation[..x/y]\t= vm\n",
		    bconf) > 0;
		if (ok) {
			free(bconf);
			answer_free(&ans);
		}
		at("bse2/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		at("bse2", root, sizeof(root));
		at("bse2.log", log, sizeof(log));
		at("bse2.in", in, sizeof(in));
		for (i = 0; ok && i < sizeof(run) / sizeof(run[0]); i++) {
			puts_to(p, before, 0644);
			puts_to(in, run[i].in, 0600);
			(void)fflush(NULL);
			if ((pid = fork()) == 0) {
				if (freopen(in, "r", stdin) == NULL ||
				    freopen(log, "w", stdout) == NULL ||
				    dup2(STDOUT_FILENO, STDERR_FILENO) < 0)
					_exit(99);
				st = byol_session_edit(root, cg, NULL, 0);
				if (st == 0 && strcmp(run[i].in, "done\ndone\n") ==
				    0)
					st = byol_session_edit(root, cg, NULL,
					    0);
				(void)fflush(NULL);
				/* Not exit: the test's own cleanup is atexit's. */
				_exit(st);
			}
			ok = pid > 0 && waitpid(pid, &st, 0) == pid &&
			    WIFEXITED(st) && WEXITSTATUS(st) == run[i].rc;
			got = slurp(log, &glen);
			ok = ok && got != NULL &&
			    strstr((char *)got, run[i].says) != NULL;
			free(got);
			got = ok ? slurp(p, &glen) : NULL;
			ok = got != NULL && strcmp((char *)got, before) == 0;
			free(got);
			if (!ok) {
				(void)snprintf(buf, sizeof(buf), "run %zu: %s",
				    i, run[i].says);
				show_log("bse2.log");
			}
		}
		free(before);
	}
	if (ok)
		PASS();
	else
		FAILM(buf);

	TEST("byol's config: peers = yes writes byol_peers once, no none, "
	    "and conf_check takes it");
	{
		struct install_answer	 ans;
		char			 pp[600], line[1400], *bconf;
		const char		*yn[] = { "yes", "no" };

		ok = 1;
		for (i = 0; ok && i < 2; i++) {
			(void)snprintf(line, sizeof(line), "%speers = %s\n",
			    byol_sessions, yn[i]);
			at("byol-peers.plan", pp, sizeof(pp));
			puts_to(pp, line, 0600);
			if (answer_parse(pp, &ans) != 0) {
				(void)snprintf(buf, sizeof(buf), "peers = %s: "
				    "not parsed", yn[i]);
				ok = 0;
				break;
			}
			bconf = appliance_byol_conf(&ans);
			ok = bconf != NULL && count_of(bconf,
			    "byol_peers\t\t= 1\n") == (i == 0 ? 1 : 0);
			if (!ok)
				(void)snprintf(buf, sizeof(buf), "peers = %s: "
				    "byol_peers not as it says", yn[i]);
			if (ok && i == 0) {
				at("byol-peers.conf", pp, sizeof(pp));
				puts_to(pp, bconf, 0600);
				(void)snprintf(line, sizeof(line),
				    "'%s/conf_check' '%s' 2>&1", bindir, pp);
				ok = system(line) == 0;
				(void)snprintf(buf, sizeof(buf),
				    "conf_check refused it");
			}
			free(bconf);
			answer_free(&ans);
		}
	}
	if (ok)
		PASS();
	else
		FAILM(buf);
}

/* The boot update: upgrade_boot on an ESP directory. */
static void
update_boot(struct built *b)
{
	char		 buf[8192], p[600], q[600];
	int		 ok;

	{
		struct up_state	 was, is;
		struct up	 u;
		struct timespec	 t;
		char		 bn[KEYS_BLOB_NAME_LEN + 1], e[512], env[64];
		struct keys_config cc;
		uint8_t		 dg[KEYS_IMAGE_SHA_LEN], *keep;
		size_t		 klen, k, nb0, nb1;
		struct statx_timestamp bt0[UP_FILES], bt1[UP_FILES];
		pid_t		 pid;
		int		 st, held;

		releases_up();
		(void)snprintf(env, sizeof(env), "SWM_IMAGE_ARCH=%u",
		    KEYS_IMAGE_ARCH == 1 ? 2 : 1);
		release_of("r6arch", 0, UP_VERSION + 1, UP_DATE, env);
		(void)snprintf(env, sizeof(env), "SWM_IMAGE_HANDOFF=%u",
		    KEYS_HANDOFF_VERSION - 1);
		release_of("r6hand", 0, UP_VERSION + 1, UP_DATE, env);
		release_of("r4", 0, UP_VERSION - 1, UP_DATE, "");
		release_of("r5old", 0, UP_VERSION, UP_DATE - 2, "");
		release_of("r5", 0, UP_VERSION, UP_DATE, "");
		release_of("r7", 0, UP_VERSION + 2, UP_DATE, "");
		memset(&u, 0, sizeof(u));
		u.user[0] = users[0];
		u.user[1] = users[1];
		u.pass[0] = passes[0];
		u.pass[1] = passes[1];

		TEST("update-boot: "
		    "A boots the release, B A's old, each paired");
		u.esp = "up1";
		u.rel = "r6";
		at("up1", e, sizeof(e));
		nb0 = nb1 = 0;
		ok = esp_at("up1", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    btimes(e, bt0, UP_FILES, &nb0) == 0 &&
		    up_state_of("up1", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 && u.wiped &&
		    up_state_of("up1", &is) == 0 && up_done(&was, &is, "r6");
		if (ok)
			PASS();
		else
			FAILM(buf);

		TEST("update-boot: "
		    "no .new left; every ESP file the update's time");
		memset(&t, 0, sizeof(t));
		at("up1", e, sizeof(e));
		if (ok && !has_new("up1") && one_mtime(e, &t, 0) &&
		    t.tv_sec == UP_STAMP && t.tv_nsec == 0)
			PASS();
		else
			FAILM("a .new is left, or a time is not the update's");

		/*
		 * Every file born again, the ones not changed too, in name
		 * order: no creation time says which were written.
		 */
		TEST("update-boot: every ESP file born again, in name order");
		if (ok && btimes(e, bt1, UP_FILES, &nb1) == 0 &&
		    reborn(bt0, nb0, bt1, nb1))
			PASS();
		else
			FAILM("a creation time kept, or out of order");

		/* Each refusal leaves the ESP as it was, times and all. */
		u.esp = "up2";
		if (esp_at("up2", UP_VERSION, UP_DATE, 0, "") != 0)
			errx(1, "esp_at up2");
		TEST("update-boot refused: a release not the release key's");
		u.rel = "r6bad";
		if (up_refused(&u, "release: boot image: not signed by "
		    "release key", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: a release for another architecture");
		u.rel = "r6arch";
		if (up_refused(&u, "release: boot image: other architecture "
		    "or handoff", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: a release for another handoff");
		u.rel = "r6hand";
		if (up_refused(&u, "other architecture or handoff", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: a slot's session color #rrggbb (a "
		    "comment now)");
		u.esp = "up2hash";
		esp_conf_extra = "session_color[ab]\t= #2e8bc0\n";
		if (esp_at("up2hash", UP_VERSION, UP_DATE, 0, "") != 0)
			errx(1, "esp_at up2hash");
		esp_conf_extra = NULL;
		u.rel = "r6";
		if (up_refused(&u,
		    "the boot's settings hold a session color as #rrggbb",
		    buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: "
		    "slot B's session color #rrggbb, spaced");
		u.esp = "up2hashb";
		esp_conf_slot = 1;
		esp_conf_extra = "session_color[ab] =   #8b2e2e\n";
		if (esp_at("up2hashb", UP_VERSION, UP_DATE, 0, "") != 0)
			errx(1, "esp_at up2hashb");
		esp_conf_extra = NULL;
		esp_conf_slot = 0;
		if (up_refused(&u,
		    "the fallback's settings hold a session color",
		    buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		u.esp = "up2";
		TEST("update-boot refused: an older version than A's");
		u.rel = "r4";
		if (up_refused(&u, "older than the boot's ", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: A's version, an older date");
		u.rel = "r5old";
		if (up_refused(&u, "older than the boot's ", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: "
		    "an ESP time not whole, even seconds");
		u.rel = "r6";
		u.stamp = UP_STAMP + 1;
		if (up_refused(&u, "time is not whole even seconds", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		u.stamp = 0;
		/* One update at a time: another's lock, nothing read. */
		TEST("update-boot refused: another update holds the ESP");
		held = esp_held("up2");
		if (held >= 0 && up_refused(&u, "another update holds the boot "
		    "partition", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		if (held >= 0)
			(void)close(held);
		TEST("update-boot refused: A and B one username");
		u.user[1] = users[0];
		u.pass[1] = passes[0];
		if (up_refused(&u, "fallback username: the first one's", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		u.user[1] = users[1];
		TEST("update-boot refused: "
		    "a wrong password for A, no name said");
		u.pass[0] = "wrong-one";
		u.pass[1] = passes[1];
		if (up_refused(&u, "wrong username or password", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot refused: "
		    "a wrong password for B, no name said");
		u.pass[0] = passes[0];
		u.pass[1] = "wrong-one";
		if (up_refused(&u, "wrong fallback username or password", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		u.pass[1] = passes[1];

		/*
		 * update's credentials on a terminal: a wrong password said
		 * and both slots asked again, the ESP as it was; Ctrl-C at a
		 * password, exit 3 (nothing written), the echo back.  byol's
		 * password the same, asked until its root takes it.
		 */
		TEST("update: a wrong password asked again, then taken");
		{
			static const char *const	typed[] = { "marco",
			    "wrong-one", "", "marco", "banana12", "" };
			static struct tty_leg		tl;
			char				*s0, *s1;
			size_t				 n0, n1;
			int				 rc;

			s0 = snap("up2", &n0);
			tl.b = b;
			tl.run = tty_creds;
			tl.arg = (void *)"up2";
			tl.typed = typed;
			tl.ntyped = sizeof(typed) / sizeof(typed[0]);
			rc = tty_passwords(&tl);
			s1 = snap("up2", &n1);
			/* The username not shown: it picks the world. */
			ok = rc == 0 && count_of(tl.err,
			    "wrong username or password") == 1 &&
			    count_of(tl.out, "Password? (will not echo) ") ==
			    2 &&
			    strstr(tl.echo, "marco") == NULL &&
			    secrets_none(tl.err) && n0 == n1 &&
			    memcmp(s0, s1, n0) == 0;
			if (!ok)
				printf("\n    exit %d; stdout:\n%s    stderr:\n"
				    "%s\n", rc, tl.out, tl.err);
			free(s0);
			free(s1);
		}
		if (ok)
			PASS();
		else
			FAILM("not asked again, or not taken");
		TEST("update: Ctrl-C at a password, exit 3, nothing written");
		{
			static const char *const	typed[] = { "marco",
			    E2E_TTY_INTR };
			static struct tty_leg		tl;
			char				*s0, *s1;
			size_t				 n0, n1;
			int				 rc;

			s0 = snap("up2", &n0);
			tl.b = b;
			tl.run = tty_creds;
			tl.arg = (void *)"up2";
			tl.typed = typed;
			tl.ntyped = sizeof(typed) / sizeof(typed[0]);
			rc = tty_passwords(&tl);
			s1 = snap("up2", &n1);
			ok = rc == INSTALL_EXIT_UNWRITTEN && tl.echo_on &&
			    strstr(tl.err, "interrupted: nothing taken") !=
			    NULL && n0 == n1 && memcmp(s0, s1, n0) == 0;
			if (!ok)
				printf("\n    exit %d, echo %s; stderr:\n%s\n",
				    rc, tl.echo_on ? "on" : "off", tl.err);
			free(s0);
			free(s1);
		}
		if (ok)
			PASS();
		else
			FAILM("Ctrl-C at a password not exit 3");
		TEST("byol update: a wrong password asked again; Ctrl-C or empty, "
		    "exit 3");
		{
			static const char *const	typed[] = { "wrong-one",
			    "wrong-two", "banana12" },
			    *intr[] = { E2E_TTY_INTR }, *empty[] = { "" };
			static struct tty_leg		tl;
			int				rc, rc2;

			tl.b = b;
			tl.run = tty_pass_until;
			tl.arg = (void *)"banana12";
			tl.typed = typed;
			tl.ntyped = sizeof(typed) / sizeof(typed[0]);
			rc = tty_passwords(&tl);
			ok = rc == 0 &&
			    count_of(tl.err, "Wrong password, try again.") == 2 &&
			    count_of(tl.out, "Password? (will not echo, Enter to "
			    "stop) ") == 3;
			if (!ok)
				printf("\n    exit %d; stderr:\n%s\n", rc,
				    tl.err);
			tl.typed = intr;
			tl.ntyped = 1;
			rc2 = tty_passwords(&tl);
			ok = ok && rc2 == INSTALL_EXIT_UNWRITTEN &&
			    tl.echo_on && strstr(tl.err,
			    "interrupted: nothing taken") != NULL;
			if (rc2 != INSTALL_EXIT_UNWRITTEN)
				printf("\n    Ctrl-C: exit %d\n", rc2);
			tl.typed = empty;
			rc2 = tty_passwords(&tl);
			ok = ok && rc2 == INSTALL_EXIT_UNWRITTEN;
			if (rc2 != INSTALL_EXIT_UNWRITTEN)
				printf("\n    empty: exit %d\n", rc2);
		}
		if (ok)
			PASS();
		else
			FAILM("byol's password not asked again, or Ctrl-C or "
			    "empty not exit 3");

		TEST("update-boot refused: A and B of two worlds");
		u.esp = "up3";
		u.user[1] = users[3];
		u.pass[1] = passes[3];
		if (esp_at("up3", UP_VERSION, UP_DATE, 1, "") == 0 &&
		    up_refused(&u, "the two usernames open different worlds",
		    buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		u.user[1] = users[1];
		u.pass[1] = passes[1];

		TEST("update-boot refused: "
		    "A's boot image not the release key's");
		u.esp = "up4";
		if (esp_at("up4", UP_VERSION, UP_DATE, 0,
		    "MKKEYS_OTHERKEY=1") == 0 && up_refused(&u, "the boot: boot "
		    "image: not signed by release key", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		TEST("update-boot refused: an ESP with no keys.wrap");
		u.esp = "up5";
		at("up5/" PROVISION_WRAP_NAME, p, sizeof(p));
		if (esp_at("up5", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    unlink(p) == 0 && up_refused(&u, PROVISION_WRAP_NAME, buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		TEST("update-boot refused: a keys.wrap that does not parse");
		u.esp = "up5b";
		at("up5b/" PROVISION_WRAP_NAME, p, sizeof(p));
		ok = esp_at("up5b", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    (keep = slurp(p, &klen)) != NULL;
		if (ok) {
			memset(keep, 0, klen);
			put(p, keep, klen, 0600);
			free(keep);
		}
		if (ok && up_refused(&u, "keys.wrap: not a keys.wrap", buf,
		    sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		TEST("update-boot refused: A's boot blob gone");
		u.esp = "up6";
		ok = esp_at("up6", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_blob_name("up6", KEYS_BLOB_BOOT, 0, bn) == 0;
		(void)snprintf(q, sizeof(q), "up6/%s", bn);
		at(q, p, sizeof(p));
		if (ok && unlink(p) == 0 && up_refused(&u, "the boot's files: "
		    "missing or unreadable", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		TEST("update-boot refused: B's config blob gone");
		u.esp = "up13";
		ok = esp_at("up13", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_blob_name("up13", KEYS_BLOB_CONFIG, 1, bn) == 0;
		(void)snprintf(q, sizeof(q), "up13/%s", bn);
		at(q, p, sizeof(p));
		if (ok && unlink(p) == 0 && up_refused(&u,
		    "the fallback's settings: "
		    "missing or unreadable", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");

		/*
		 * A crash inside A's pair: A's config put back as it was
		 * before an update, so it names A's old boot image.
		 */
		TEST("update-boot refused: "
		    "a torn A, its config not its image's");
		u.esp = "up7";
		ok = esp_at("up7", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_blob_name("up7", KEYS_BLOB_CONFIG, 0, bn) == 0;
		(void)snprintf(q, sizeof(q), "up7/%s", bn);
		at(q, p, sizeof(p));
		keep = ok ? slurp(p, &klen) : NULL;
		u.rel = "r6";
		ok = keep != NULL && caught(up_run, &u, buf, sizeof(buf)) == 0;
		if (ok)
			put(p, keep, klen, 0600);
		free(keep);
		u.rel = "r7";
		if (ok && up_refused(&u, "do not match", buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		u.rel = "r6";

		/*
		 * A temp blob that cannot be removed, a directory so named,
		 * for each of the four in turn, in the order they are
		 * written: B's boot image, and nothing is written; B's config,
		 * B's boot image is A's old, A as it was; A's boot image or
		 * config, and B holds A's old boot image, paired with its own
		 * config, A's config as it was.  Each way the ESP's times are
		 * one again.
		 */
		TEST("update-boot: "
		    "a blob not written: A whole, B A's old or as "
		    "was");
		ok = 1;
		for (k = 0; ok && k < 4; k++) {
			static const char *const	esps[4] = { "up8",
			    "up8c", "up9", "up9c" };
			static const int		kinds[4] = {
			    KEYS_BLOB_BOOT, KEYS_BLOB_CONFIG, KEYS_BLOB_BOOT,
			    KEYS_BLOB_CONFIG };
			size_t				bw = k == 0 ? 1 : 0;

			u.esp = esps[k];
			ok = esp_at(esps[k], UP_VERSION, UP_DATE, 0, "") == 0 &&
			    up_blob_name(esps[k], kinds[k], k < 2 ? 1 : 0,
			    bn) == 0 && up_state_of(esps[k], &was) == 0;
			(void)snprintf(q, sizeof(q), "%s/%s.new", esps[k], bn);
			at(q, p, sizeof(p));
			ok = ok && mkdir(p, 0755) == 0;
			ok = ok && caught(up_run, &u, buf, sizeof(buf)) != 0 &&
			    u.wiped && strstr(buf, "remove stale blob") !=
			    NULL && strstr(buf, "marco") == NULL &&
			    strstr(buf, k < 2 ?
			    "not written whole; the boot is "
			    "unchanged" : "not written whole; log in with the "
			    "fallback username") != NULL &&
			    up_state_of(esps[k], &is) == 0 &&
			    is.bootlen[1] == was.bootlen[bw] &&
			    memcmp(is.boot[1], was.boot[bw],
			    (size_t)was.bootlen[bw]) == 0 &&
			    is.cfglen[0] == was.cfglen[0] &&
			    memcmp(is.cfg[0], was.cfg[0],
			    (size_t)was.cfglen[0]) == 0;
			/* B's config: as it was, or naming A's old image. */
			if (ok && k < 2)
				ok = is.cfglen[1] == was.cfglen[1] &&
				    memcmp(is.cfg[1], was.cfg[1],
				    (size_t)was.cfglen[1]) == 0;
			else if (ok)
				ok = keys_image_hdr_digest(is.boot[1],
				    (size_t)is.bootlen[1], dg) == 0 &&
				    keys_config_parse(is.cfg[1],
				    (size_t)is.cfglen[1], &cc) == 0 &&
				    memcmp(cc.f[KEYS_CONFIG_BOOT], dg,
				    sizeof(dg)) == 0;
			/* A's boot image: as it was, but the last leg's. */
			if (ok && k < 3)
				ok = is.bootlen[0] == was.bootlen[0] &&
				    memcmp(is.boot[0], was.boot[0],
				    (size_t)was.bootlen[0]) == 0;
			/* Written or not, the ESP's times are one again. */
			memset(&t, 0, sizeof(t));
			at(esps[k], e, sizeof(e));
			ok = ok && one_mtime(e, &t, 0) &&
			    t.tv_sec == UP_STAMP && t.tv_nsec == 0;
			if (!ok)
				printf("\n    leg %zu: %s", k, buf);
		}
		if (ok)
			PASS();
		else
			FAILM("written, out of order, or a time "
			    "left");

		TEST("update-boot: a stale .new file is removed first");
		u.esp = "up10";
		ok = esp_at("up10", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_blob_name("up10", KEYS_BLOB_CONFIG, 0, bn) == 0;
		(void)snprintf(q, sizeof(q), "up10/%s.new", bn);
		at(q, p, sizeof(p));
		if (ok)
			puts_to(p, "a crash left this\n", 0600);
		if (ok && up_state_of("up10", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
		    !has_new("up10") && up_state_of("up10", &is) == 0 &&
		    up_done(&was, &is, "r6"))
			PASS();
		else
			FAILM(buf);

		TEST("update-boot: A's version and date again is taken");
		u.esp = "up11";
		u.rel = "r5";
		if (esp_at("up11", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_state_of("up11", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
		    up_state_of("up11", &is) == 0 && up_done(&was, &is, "r5"))
			PASS();
		else
			FAILM(buf);

		TEST("update-boot: an older release with --force is taken");
		u.esp = "up12";
		u.rel = "r4";
		u.downgrade = 1;
		if (esp_at("up12", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_state_of("up12", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
		    up_state_of("up12", &is) == 0 && up_done(&was, &is, "r4"))
			PASS();
		else
			FAILM(buf);
		u.downgrade = 0;

		/*
		 * B's username left empty: A alone takes the release, B's
		 * boot image and config as they were, byte for byte.
		 */
		TEST("update-boot: B left empty: A alone, B as it was");
		u.esp = "up1one";
		u.rel = "r6";
		u.user[1] = NULL;
		u.pass[1] = NULL;
		ok = esp_at("up1one", UP_VERSION, UP_DATE, 0, "") == 0 &&
		    up_state_of("up1one", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 && u.wiped &&
		    up_state_of("up1one", &is) == 0 &&
		    up_one_done("up1one", users[0], passes[0], NULL, NULL,
		    was.cfg[0], was.cfglen[0], "r6");
		ok = ok && is.bootlen[1] == was.bootlen[1] &&
		    memcmp(is.boot[1], was.boot[1],
		    (size_t)was.bootlen[1]) == 0 &&
		    is.cfglen[1] == was.cfglen[1] && memcmp(is.cfg[1],
		    was.cfg[1], (size_t)was.cfglen[1]) == 0 &&
		    is.wraplen == was.wraplen && memcmp(is.wrap, was.wrap,
		    was.wraplen) == 0;
		if (ok)
			PASS();
		else
			FAILM(buf);

		/*
		 * The decoy, a world of one slot: its one credential, B left
		 * empty, takes the release; the A/B world beside it is as it
		 * was, byte for byte.
		 */
		TEST("update-boot: the decoy alone; the A/B world as it was");
		{
			static uint8_t	dcfg[KEYS_CONFIG_MAX];
			uint8_t		m[KEYS_MASTER_LEN];
			char		de[512];
			ssize_t		dl = -1;

			u.esp = "up1decoy";
			u.user[0] = users[3];
			u.pass[0] = passes[3];
			at("up1decoy", de, sizeof(de));
			ok = esp_at("up1decoy", UP_VERSION, UP_DATE, 1, "") == 0 &&
			    up_state_of("up1decoy", &was) == 0 &&
			    unwrap(de, users[3], passes[3], m) == 0 &&
			    (dl = open_blob(de, m, KEYS_BLOB_CONFIG, users[3],
			    dcfg, sizeof(dcfg))) > 0;
			explicit_bzero(m, sizeof(m));
			ok = ok && caught(up_run, &u, buf, sizeof(buf)) == 0 &&
			    up_state_of("up1decoy", &is) == 0 &&
			    up_one_done("up1decoy", users[3], passes[3], &was, &is,
			    dcfg, dl, "r6");
			if (ok)
				PASS();
			else
				FAILM(buf);

			TEST("update-boot refused: the decoy alone, an older "
			    "release");
			u.esp = "up1decoyo";
			u.rel = "r4";
			if (esp_at("up1decoyo", UP_VERSION, UP_DATE, 1, "") == 0 &&
			    up_refused(&u, "older than the boot's ", buf,
			    sizeof(buf)))
				PASS();
			else
				FAILM("taken");
			TEST("update-boot refused: the decoy alone, a wrong "
			    "password");
			u.rel = "r6";
			u.pass[0] = passes[0];
			if (up_refused(&u, "wrong username or", buf,
			    sizeof(buf)))
				PASS();
			else
				FAILM("taken");
		}
		u.user[0] = users[0];
		u.pass[0] = passes[0];
		u.user[1] = users[1];
		u.pass[1] = passes[1];
		u.rel = "r6";

		/*
		 * A and B named the other way round, on up1 as its first leg
		 * left it: marco runs r6, marcob r5.  With marcob as A, r6
		 * is not older than A's, but marco, B, would go back to r5:
		 * refused; taken with --force, marcob then r6 and marco
		 * r5.
		 */
		TEST("update-boot refused: B would go back (A and B swapped)");
		u.esp = "up1";
		u.rel = "r6";
		u.downgrade = 0;
		u.user[0] = users[1];
		u.pass[0] = passes[1];
		u.user[1] = users[0];
		u.pass[1] = passes[0];
		{
			/* UP_DATE as the refusal says it, UTC. */
			struct tm	tm;
			time_t		ut = (time_t)UP_DATE;
			char		d[40];

			(void)gmtime_r(&ut, &tm);
			(void)strftime(d, sizeof(d), "%Y-%m-%d %H:%M UTC",
			    &tm);
			(void)snprintf(q, sizeof(q), "the boot "
			    KEYS_IMAGE_VERSION_FMT " %s is older than "
			    "the fallback's "
			    KEYS_IMAGE_VERSION_FMT,
			    KEYS_IMAGE_VERSION_ARGS(UP_VERSION), d,
			    KEYS_IMAGE_VERSION_ARGS(UP_VERSION + 1));
		}
		if (up_refused(&u, q, buf, sizeof(buf)))
			PASS();
		else
			FAILM("taken");
		TEST("update-boot: B going back with --force is taken");
		u.downgrade = 1;
		ok = up_state_of("up1", &was) == 0 &&
		    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
		    up_state_of("up1", &is) == 0;
		up_swap(&was);
		up_swap(&is);
		if (ok && up_done(&was, &is, "r6"))
			PASS();
		else
			FAILM(buf);
		u.downgrade = 0;
		u.user[0] = users[0];
		u.pass[0] = passes[0];
		u.user[1] = users[1];
		u.pass[1] = passes[1];

		/*
		 * The release's stub: held to the release key, to no handoff,
		 * to the release's version and date, and to pinning the key;
		 * then written as the loader, last, when the loader is not it.
		 */
		{
			struct keys_image_hdr	 hr, hx;
			uint8_t			*rel, *sb, *raw, *got;
			size_t			 rl, sl, gl;
			char			 d[512], s[600], l[700], cmd[2048];
			const char		*why;
			int			 test;

			at("r6", d, sizeof(d));
			(void)snprintf(s, sizeof(s), "%s/%s", d, APPLIANCE_IMAGE);
			rel = slurp(s, &rl);
			(void)snprintf(s, sizeof(s), "%s/%s", d,
			    APPLIANCE_STUB_SIGNED);
			sb = slurp(s, &sl);
			if (rel == NULL || sb == NULL ||
			    provision_image_bad(appliance_release_key(&test),
			    rel, rl, &hr, KEYS_HANDOFF_VERSION) != NULL)
				errx(1, "r6's release and stub");

			TEST("update-boot: the release's stub is taken");
			why = upgrade_stub_bad(appliance_release_key(&test),
			    &hr, sb, sl, &hx);
			if (why == NULL && hx.handoff == KEYS_IMAGE_NO_HANDOFF &&
			    hx.version == hr.version && hx.date == hr.date)
				PASS();
			else
				FAILM(why != NULL ? why : "its header");

			TEST("update-boot: a boot image is not a stub");
			why = upgrade_stub_bad(appliance_release_key(&test),
			    &hr, rel, rl, &hx);
			if (why != NULL && strstr(why, "handoff") != NULL)
				PASS();
			else
				FAILM(why != NULL ? why : "taken");

			TEST("update-boot: another release's stub is refused");
			free(sb);
			at("r7", d, sizeof(d));
			(void)snprintf(s, sizeof(s), "%s/%s", d,
			    APPLIANCE_STUB_SIGNED);
			if ((sb = slurp(s, &sl)) == NULL)
				errx(1, "r7's stub");
			why = upgrade_stub_bad(appliance_release_key(&test),
			    &hr, sb, sl, &hx);
			if (why != NULL && strstr(why, "version or date") != NULL)
				PASS();
			else
				FAILM(why != NULL ? why : "taken");

			TEST("update-boot: a stub pinning another key is refused");
			free(sb);
			at("r6nopk", d, sizeof(d));
			(void)mkdir(d, 0755);
			(void)snprintf(s, sizeof(s), "%s/stub", d);
			if ((raw = malloc(4096)) == NULL)
				err(1, "malloc");
			stub_payload_of(raw, 4096);
			memset(raw + 64, 0, KEYS_SIGN_PK_LEN);
			put(s, raw, 4096, 0644);
			free(raw);
			(void)snprintf(cmd, sizeof(cmd), "SWM_IMAGE_VERSION=%u "
			    "SWM_IMAGE_DATE=%llu '%s/mkkeys' -b '%s' '%s' "
			    "2>/dev/null", UP_VERSION + 1, UP_DATE, bindir, d, s);
			if (system(cmd) != 0)
				errx(1, "mkkeys -b r6nopk");
			(void)snprintf(s, sizeof(s), "%s/%s", d,
			    APPLIANCE_STUB_SIGNED);
			if ((sb = slurp(s, &sl)) == NULL)
				errx(1, "r6nopk's stub");
			why = upgrade_stub_bad(appliance_release_key(&test),
			    &hr, sb, sl, &hx);
			if (why != NULL && strstr(why, "pin") != NULL)
				PASS();
			else
				FAILM(why != NULL ? why : "taken");
			free(sb);

			TEST("update-boot: the stub becomes the loader, with "
			    "the slots");
			u.esp = "up15";
			u.rel = "r6";
			u.stub = "r6";
			at("up15", e, sizeof(e));
			ok = esp_at("up15", UP_VERSION, UP_DATE, 0, "") == 0;
			(void)snprintf(l, sizeof(l), "%s/EFI", e);
			ok = ok && mkdir(l, 0755) == 0;
			(void)snprintf(l, sizeof(l), "%s/" APPLIANCE_ESP_BOOT_DIR,
			    e);
			ok = ok && mkdir(l, 0755) == 0;
			(void)snprintf(l, sizeof(l), "%s/" APPLIANCE_ESP_BOOT_DIR
			    "/" APPLIANCE_ESP_LOADER, e);
			puts_to(l, "MZ the loader there before\n", 0644);
			ok = ok && up_state_of("up15", &was) == 0 &&
			    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
			    u.wiped && up_state_of("up15", &is) == 0 &&
			    up_done(&was, &is, "r6") && !has_new("up15");
			got = ok ? slurp(l, &gl) : NULL;
			at("r6", d, sizeof(d));
			(void)snprintf(s, sizeof(s), "%s/stub", d);
			raw = slurp(s, &sl);
			if (ok && got != NULL && raw != NULL && gl == sl &&
			    memcmp(got, raw, gl) == 0)
				PASS();
			else
				FAILM(ok ? "the loader is not the release's stub" :
				    buf);
			free(got);

			TEST("update-boot: the loader the stub already: as it is");
			ok = up_state_of("up15", &was) == 0 &&
			    caught(up_run, &u, buf, sizeof(buf)) == 0 &&
			    up_state_of("up15", &is) == 0 && !has_new("up15");
			got = ok ? slurp(l, &gl) : NULL;
			if (ok && got != NULL && raw != NULL && gl == sl &&
			    memcmp(got, raw, gl) == 0)
				PASS();
			else
				FAILM(ok ? "loader changed" : buf);
			free(got);
			free(raw);
			free(rel);
			u.stub = NULL;
		}

		/*
		 * The keys' pages cannot be pinned, in a child: RLIMIT_MEMLOCK
		 * 0, and as root no capability past it (the ESP is root's
		 * own then).  Refused before a master is unwrapped.
		 */
		TEST("update-boot refused: "
		    "keys that cannot be locked in memory");
		u.esp = "up14";
		if (esp_at("up14", UP_VERSION, UP_DATE, 0, "") != 0)
			errx(1, "esp_at up14");
		(void)fflush(stdout);
		if ((pid = fork()) == 0) {
			struct rlimit	rl = { 0, 0 };

			_exit(session_caps_drop_phase2(0) == 0 &&
			    setrlimit(RLIMIT_MEMLOCK, &rl) == 0 &&
			    up_refused(&u, "mlock update keys", buf,
			    sizeof(buf)) ? 0 : 1);
		}
		if (pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0)
			PASS();
		else
			FAILM("taken, or refused for another reason");
		explicit_bzero(&was, sizeof(was));
		explicit_bzero(&is, sizeof(is));
	}
}

/* swmtool itself, without root: -S names a fixture. */
static void
swmtool_cli(struct built *b)
{
	char		 buf[8192], p[600], q[600];
	int		 ok;

	{
		char	sys[600], ans[600], mine[600], pwf[600];
		char	*av[10];

		at("sys", p, sizeof(p));
		(void)mkdir(p, 0755);
		at("sys/sdz", p, sizeof(p));
		(void)mkdir(p, 0755);
		at("sys/sdz/size", p, sizeof(p));
		puts_to(p, "134217728\n", 0644);	/* 64 GiB */
		at("sys/sdz/removable", p, sizeof(p));
		puts_to(p, "0\n", 0644);
		at("sys", sys, sizeof(sys));
		/* A swap of its own: auto is this machine's RAM, any size. */
		answer_at("s.conf", "us", "/dev/sdz", "UTC", REPO,
		    "swap = 1G\n");
		at("s.conf", ans, sizeof(ans));
		passwords_at("pw", 0600, 0);
		at("pw", pwf, sizeof(pwf));
		releases_up();

		TEST("swmtool built with no release key lays nothing down");
		(void)snprintf(mine, sizeof(mine), "%s/swmtool-nokey",
		    bindir);
		av[0] = mine;
		av[1] = w_install;
		av[2] = w_dry;
		av[3] = w_sys;
		av[4] = sys;
		av[5] = ans;
		av[6] = NULL;
		if (access(mine, X_OK) != 0)
			SKIPM("swmtool-nokey not built (make swmtool-nokey)");
		else if (run_log("nokey", "rel", NULL, av) != 0 &&
		    logged("nokey", "built with no release key"))
			PASS();
		else
			FAILM("it took the answer");

		/*
		 * swmtool-test, copied to dir/bin: the release it reads is
		 * dir/release, beside it.
		 */
		(void)snprintf(q, sizeof(q), "%s/swmtool-test", bindir);
		at("bin", p, sizeof(p));
		(void)mkdir(p, 0755);
		at("bin/swmtool", mine, sizeof(mine));
		{
			uint8_t	*t;
			size_t	 tlen;

			if ((t = slurp(q, &tlen)) == NULL)
				err(1, "%s (make swmtool-test)", q);
			put(mine, t, tlen, 0755);
			free(t);
		}
		av[0] = mine;

		TEST("off a loop device the release hook is not honoured");
		if (run_log("hook", "rel", "fill", av) != 0 &&
		    logged("hook", APPLIANCE_STUB) &&
		    !logged_quiet("hook", "test hook"))
			PASS();
		else
			FAILM("the hook was honoured");

		TEST("a dry run with worlds: the release beside it, the plan");
		release_at("release", 0);
		{
			char	*dv[9];

			/* The passwords handed in: the dry run shows none. */
			dv[0] = mine;
			dv[1] = w_install;
			dv[2] = w_dry;
			dv[3] = w_passwords;
			dv[4] = pwf;
			dv[5] = w_sys;
			dv[6] = sys;
			dv[7] = ans;
			dv[8] = NULL;
			ok = run_log("dry", NULL, NULL, dv) == 0;
		}
		if (ok && logged("dry", "1. Old boot partition") &&
		    logged("dry", "2. Partitioning: boot") &&
		    logged("dry", "3. Partition check") &&
		    logged("dry", "4. Formatting: boot") &&
		    logged("dry", "5. Boot loader, 3 worlds, 8 images") &&
		    log_secret_free("dry"))
			PASS();
		else
			FAILM("the dry run failed");

		/*
		 * A backup disk, a USB disk by its by-id name (-D, the
		 * fixture's /dev): the dry run formats it; the loop guard
		 * holds it as the disk's, so a loop install with a backup
		 * disk that is no loop is refused, naming it, nothing run.
		 */
		TEST("a backup disk: in the dry run; the loop guard holds it");
		{
			char	*dv[11], bsys[600], bdev[600];

			at("bsys/usb1/1-1/block/sdu", p, sizeof(p));
			(void)mkdirs(p, 0755);
			at("bsys/blk", bsys, sizeof(bsys));
			(void)mkdir(bsys, 0755);
			at("bsys/blk/sdu", p, sizeof(p));
			(void)symlink("../usb1/1-1/block/sdu", p);
			at("bsys/blk/sdu/size", p, sizeof(p));
			puts_to(p, "134217728\n", 0644);
			at("bsys/blk/sdu/removable", p, sizeof(p));
			puts_to(p, "1\n", 0644);
			at("bsys/blk/loop9999", p, sizeof(p));
			(void)mkdir(p, 0755);
			at("bsys/blk/loop9999/size", p, sizeof(p));
			puts_to(p, "134217728\n", 0644);
			at("bsys/blk/loop9999/removable", p, sizeof(p));
			puts_to(p, "0\n", 0644);
			at("bdev/disk/by-id", p, sizeof(p));
			(void)mkdirs(p, 0755);
			at("bdev/disk/by-id/usb-WD_Elements_SU-0:0", p,
			    sizeof(p));
			(void)symlink("../../sdu", p);
			at("bdev", bdev, sizeof(bdev));
			answer_at("bk.conf", "us", FAKE_DISK, "UTC", REPO,
			    "swap = 1G\nbackup_disk = "
			    "/dev/disk/by-id/usb-WD_Elements_SU-0:0\n");
			at("bk.conf", q, sizeof(q));
			dv[0] = mine;
			dv[1] = w_install;
			dv[2] = w_dry;
			dv[3] = w_passwords;
			dv[4] = pwf;
			dv[5] = w_sys;
			dv[6] = bsys;
			dv[7] = w_devroot;
			dv[8] = bdev;
			dv[9] = q;
			dv[10] = NULL;
			ok = run_log("bkdry", NULL, NULL, dv) == 0 &&
			    logged("bkdry", "4. Formatting: boot, 1024 MiB "
			    "swap, random fill, backup disk") &&
			    logged("bkdry", "/dev/sdu");
			dv[2] = w_passwords;
			dv[3] = pwf;
			dv[4] = w_sys;
			dv[5] = bsys;
			dv[6] = w_devroot;
			dv[7] = bdev;
			dv[8] = q;
			dv[9] = NULL;
			ok = ok && run_log("bkloop", NULL, NULL, dv) == 3 &&
			    logged("bkloop", "refusing to install to /dev/sdu: "
			    "it is not loop device");
		}
		if (ok)
			PASS();
		else
			FAILM("not in the dry run, or past the loop guard");

		/*
		 * The fill's words, as appliance_compute makes them, to
		 * swmtool fill root itself: taken (it runs, and fails at the
		 * missing local repo), not refused as a misuse; one word short
		 * is.
		 */
		TEST("a root's fill argv is the one swmtool fill root takes");
		answer_at("loc.conf", "us", FAKE_DISK, "UTC",
		    "/nonexistent-repo", NULL);
		b->answer = "loc.conf";
		ok = caught(build, b, buf, sizeof(buf)) == 0;
		if (ok) {
			char	*fv[13], fmnt[600], tool[600];
			char	 w_bad_apps[] = "htop;id";
			size_t	 k;

			(void)snprintf(tool, sizeof(tool), "%s/swmtool-test",
			    bindir);
			at("fillmnt", fmnt, sizeof(fmnt));
			(void)mkdir(fmnt, 0755);
			fv[0] = tool;
			for (k = 1; b->app.fill[0][k] != NULL && k < 12; k++)
				fv[k] = b->app.fill[0][k];
			fv[k++] = fmnt;
			fv[k] = NULL;
			ok = k == 12 && run_log("fillr", NULL, NULL, fv) == 1 &&
			    !logged_quiet("fillr", "usage");
			/* Its own packages not xbps names: a misuse. */
			fv[8] = w_bad_apps;
			ok = ok && run_log("fillr3", NULL, NULL, fv) == 2 &&
			    logged("fillr3", "own packages");
			fv[8] = b->app.fill[0][8];
			/* One word short: a misuse. */
			fv[k - 2] = fmnt;
			fv[k - 1] = NULL;
			ok = ok && run_log("fillr2", NULL, NULL, fv) == 2 &&
			    logged("fillr2", "usage");
		}
		unbuild(b);
		b->answer = "a.conf";
		if (ok)
			PASS();
		else
			FAILM("the fill's argv and swmtool fill root disagree");

		TEST("--passwords with an answer of no worlds: refused");
		at("byol.conf", p, sizeof(p));
		puts_to(p, "base = byol\nkeyboard = us\ndisk = /dev/sdz\n"
		    "timezone = UTC\nhostname = h\nuser = u\n"
		    "password_hash = " HASH "\n", 0600);
		av[2] = w_dry;
		av[3] = w_passwords;
		av[4] = pwf;
		av[5] = w_sys;
		av[6] = sys;
		av[7] = p;
		av[8] = NULL;
		if (run_log("byol", NULL, NULL, av) == 2 &&
		    logged("byol", "--passwords: answer has no worlds"))
			PASS();
		else
			FAILM("taken");

		/*
		 * swmtool update-boot: the release read and checked before any
		 * credential is asked.  --passwords names no file, so a
		 * credential asked for is said; --esp /dev/null, so none of
		 * the host's is found by its label.
		 */
		{
			char	nopw[600], rel[600], *uv[8], *dv[10];
			char	*xv[5];
			size_t	k;
			int	left;

			at("nopw", nopw, sizeof(nopw));
			uv[0] = mine;
			uv[1] = w_upgrade;
			uv[2] = nopw;
			uv[3] = nopw;
			uv[4] = NULL;
			/*
			 * swmtool help says each command, unlock and update
			 * first; the usage names the commands and points at
			 * it.
			 */
			TEST("swmtool help: each command, unlock and update "
			    "first");
			dv[0] = mine;
			dv[1] = (char *)"help";
			dv[2] = NULL;
			if (run_log("uhelp", NULL, NULL, dv) == 0 &&
			    logged("uhelp", "\n  unlock USER  ") &&
			    logged("uhelp", "first, once: for open, "
			    "points, share, place,\n                       "
			    "     totp, world\n  update [RELEASE] ") &&
			    logged("uhelp", "\n  update-root USER ") &&
			    logged("uhelp", "\n  place show USER ") &&
			    logged("uhelp", "\n  place restore HOUR ") &&
			    logged("uhelp", "\n  place phrase USER ") &&
			    logged("uhelp", "\n  place world PLACE ") &&
			    logged("uhelp", "\n  esp restore ") &&
			    logged("uhelp", "\n  plan [-B base] [-K kbd] ") &&
			    logged("uhelp", "\n  install PLAN ") &&
			    logged("uhelp", "\n  release sign ") &&
			    logged("uhelp", "\n  kernel-verify FLAVOR ") &&
			    logged("uhelp", "\n  recover ") &&
			    (dv[1] = (char *)"bogus") != NULL &&
			    run_log("uhelp2", NULL, NULL, dv) == 2 &&
			    logged("uhelp2", " session, place, share, world, "
			    "esp, release, vm,\n             kernel-verify, "
			    "recover, totp, store, tt\n") &&
			    logged("uhelp2", "swmtool help: what each command "
			    "does\n"))
				PASS();
			else
				FAILM("no help, or the usage does not name it");

			TEST("swmtool update-boot: "
			    "one release at most, or a "
			    "usage");
			xv[0] = uv[0];
			xv[1] = (char *)"update";
			xv[2] = (char *)"a";
			xv[3] = (char *)"b";
			xv[4] = NULL;
			if (run_log("ulu", NULL, NULL, uv) == 2 &&
			    usage_one("ulu", "usage: swmtool update-boot ") &&
			    run_log("ulx", NULL, NULL, xv) == 2 &&
			    usage_one("ulx", "usage: swmtool update ["))
				PASS();
			else
				FAILM("taken");

			/*
			 * No release named: the one beside swmtool, as on the
			 * stick (bin/swmtool, release/dom0.signed), said by
			 * its path; a TEST key is not said again.
			 */
			TEST("swmtool update-boot: "
			    "no release, the one beside "
			    "swmtool");
			{
				char	ob[600], orl[600], *ov[3];
				uint8_t	*sw;
				size_t	bl;

				at("own", ob, sizeof(ob));
				(void)mkdir(ob, 0755);
				at("own/bin", ob, sizeof(ob));
				(void)mkdir(ob, 0755);
				at("own/release", orl, sizeof(orl));
				at("r6bad", rel, sizeof(rel));
				(void)symlink(rel, orl);
				at("own/bin/swmtool", ob, sizeof(ob));
				if ((sw = slurp(mine, &bl)) == NULL)
					err(1, "%s", mine);
				put(ob, sw, bl, 0755);
				free(sw);
				ov[0] = ob;
				ov[1] = w_upgrade;
				ov[2] = NULL;
				if (run_log("ulo", NULL, NULL, ov) ==
				    INSTALL_EXIT_UNWRITTEN &&
				    logged("ulo", "update-boot: release: "
				    "boot image: not signed by release key") &&
				    !logged_quiet("ulo", "TEST release key"))
					PASS();
				else
					FAILM("not the one beside swmtool");
			}

			TEST("swmtool update-boot: "
			    "with no release key, nothing");
			(void)snprintf(rel, sizeof(rel), "%s/swmtool-nokey",
			    bindir);
			uv[0] = rel;
			uv[2] = nopw;
			uv[3] = NULL;
			if (run_log("uln", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("uln", "built with no release key") &&
			    !logged_quiet("uln", "release: "))
				PASS();
			else
				FAILM("taken");
			uv[0] = mine;

			TEST("swmtool update-boot: "
			    "a release not there, said once");
			if (run_log("ulr", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("ulr", "swmtool: release: No such file") &&
			    !logged_quiet("ulr", "boot image: none"))
				PASS();
			else
				FAILM("taken, or said twice");

			TEST("swmtool update-boot: "
			    "a broken release, before any "
			    "credential");
			at("r6bad/" APPLIANCE_IMAGE, rel, sizeof(rel));
			uv[2] = w_passwords;
			uv[3] = nopw;
			uv[4] = rel;
			uv[5] = NULL;
			if (run_log("ul0", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("ul0", "release: boot image: not signed "
			    "by release key") &&
			    !logged_quiet("ul0", "--passwords"))
				PASS();
			else
				FAILM("a credential asked for first, or taken");

			/* Root: the credentials next; else refused for it. */
			TEST("swmtool update-boot: "
			    "a good release, then root, then "
			    "credentials");
			at("r6bad/" APPLIANCE_IMAGE, rel, sizeof(rel));
			uv[2] = w_esp;
			uv[3] = (char *)"/dev/null";
			uv[4] = w_passwords;
			uv[5] = nopw;
			uv[6] = rel;
			uv[7] = NULL;
			/* A bad one, the same words: refused before root. */
			ok = run_log("ul1b", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("ul1b", "not signed by release key") &&
			    !logged_quiet("ul1b", "root only") &&
			    !logged_quiet("ul1b", "--passwords");
			at("r6/" APPLIANCE_IMAGE, rel, sizeof(rel));
			ok = ok && run_log("ul1", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    !logged_quiet("ul1", "not signed by release key");
			if (geteuid() != 0)
				ok = ok && logged("ul1", "root only") &&
				    !logged_quiet("ul1", "--passwords");
			else
				ok = ok && logged("ul1", "--passwords");
			if (ok)
				PASS();
			else
				FAILM("out of order, or taken");

			/* --force, a word the command takes: no usage. */
			TEST("swmtool update-boot --force: taken as a word");
			dv[0] = mine;
			dv[1] = w_upgrade;
			dv[2] = w_force;
			for (k = 2; uv[k] != NULL; k++)
				dv[k + 1] = uv[k];
			dv[k + 1] = NULL;
			at("r6bad/" APPLIANCE_IMAGE, rel, sizeof(rel));
			ok = run_log("uldb", NULL, NULL, dv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("uldb", "not signed by release key") &&
			    !logged_quiet("uldb", "root only") &&
			    !logged_quiet("uldb", "--passwords");
			at("r6/" APPLIANCE_IMAGE, rel, sizeof(rel));
			ok = ok && run_log("uld", NULL, NULL, dv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    !logged_quiet("uld", "usage") &&
			    !logged_quiet("uld", "not signed by release key");
			if (geteuid() != 0)
				ok = ok && logged("uld", "root only");
			else
				ok = ok && logged("uld", "--passwords");
			if (ok)
				PASS();
			else
				FAILM("a usage, or out of order");

			/*
			 * Not dumpable from its start: a fetch that stalls (a
			 * listener that never answers) holds swmtool before it
			 * reads anything, and its /proc entry is then root's,
			 * as a process of ours is only when it is not
			 * dumpable.  As root every entry is root's: the
			 * unprivileged run is the proof.
			 */
			TEST("swmtool update-boot: "
			    "not dumpable before anything is "
			    "read");
			if (system("command -v curl >/dev/null 2>&1") != 0)
				SKIPM("no curl");
			else {
				ok = stall_dumpable("ulp", uv);
				uv[6] = rel;
				if (ok)
					PASS();
				else
					FAILM("dumpable, or not refused");
			}

			/* Rescue runs the URL form: its own set fetches. */
			TEST("swmtool update-boot: "
			    "the rescue set carries curl");
			(void)snprintf(q, sizeof(q), " %s ",
			    answer_pkgset_packages("rescue"));
			if (strstr(q, " curl ") != NULL)
				PASS();
			else
				FAILM("no curl in rescue");

			TEST("swmtool update-boot: "
			    "a release by URL, fetched, "
			    "checked, removed");
			left = fetched_left();
			if (system("command -v curl >/dev/null 2>&1") != 0)
				SKIPM("no curl");
			else if (fetched("r6bad", "ul2", uv, 0) &&
			    logged("ul2", "release: boot image: not signed "
			    "by release key") &&
			    !logged_quiet("ul2", "--passwords") &&
			    fetched("r6", "ul3", uv, 0) &&
			    !logged_quiet("ul3", "not signed by release key") &&
			    logged("ul3", geteuid() != 0 ? "root only" :
			    "--passwords") && fetched_left() == left)
				PASS();
			else
				FAILM("not fetched, or not removed");

			/* A release download host answers with a 302. */
			TEST("swmtool update-boot: "
			    "a release URL that redirects, followed");
			if (system("command -v curl >/dev/null 2>&1") != 0)
				SKIPM("no curl");
			else if (fetched("r6", "ul5", uv, 1) &&
			    !logged_quiet("ul5", "not signed by release key") &&
			    !logged_quiet("ul5", "fetch release failed") &&
			    logged("ul5", geteuid() != 0 ? "root only" :
			    "--passwords") && fetched_left() == left)
				PASS();
			else
				FAILM("the redirect not followed, or not removed");

			/* Port 1 on the loopback: nothing listens. */
			TEST("swmtool update-boot: "
			    "a URL that does not answer");
			uv[6] = (char *)"http://127.0.0.1:1/dom0.signed";
			if (system("command -v curl >/dev/null 2>&1") != 0)
				SKIPM("no curl");
			else if (run_log("ul4", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("ul4", "fetch release failed") &&
			    !logged_quiet("ul4", "release: ") &&
			    fetched_left() == left)
				PASS();
			else
				FAILM("taken, or a temp file left");

			/* A password changed: its words, then root, first. */
			TEST("swmtool passwd: a usage, then root first");
			uv[1] = w_passwd;
			uv[2] = w_force;
			uv[3] = NULL;
			ok = run_log("pwc0", NULL, NULL, uv) == 2 &&
			    logged("pwc0", "usage: swmtool passwd");
			uv[2] = w_esp;
			uv[3] = (char *)"/dev/null";
			uv[4] = w_passwords;
			uv[5] = nopw;
			uv[6] = NULL;
			ok = ok && run_log("pwc1", NULL, NULL, uv) == 1 &&
			    logged("pwc1", geteuid() != 0 ? "root only" :
			    "--passwords");
			if (geteuid() != 0)
				ok = ok && !logged_quiet("pwc1", "--passwords");
			uv[1] = w_upgrade;
			if (ok)
				PASS();
			else
				FAILM("taken, or root not first");

			/*
			 * swmtool add: a usage, a repo or a package word off
			 * the answer's rule refused first, then root; a
			 * password file of another username, or of two lines.
			 */
			TEST("swmtool add: a usage, its words, root first");
			{
				static const char *const	bad[] = { "-f",
				    "a,b", "", "x;y" };
				static const char *const	one[] = { "add",
				    "update-root", "open", "close", "points",
				    "unlock", "share" };
				char	*aw[10], pf[600], uw[64];
				size_t	 w;
				int	 fd0, nul;

				aw[0] = mine;
				/*
				 * Each command of add's, no word: its own
				 * usage line alone, none of the others'.
				 */
				for (w = 0, ok = 1; ok && w < sizeof(one) /
				    sizeof(one[0]); w++) {
					aw[1] = (char *)one[w];
					aw[2] = NULL;
					(void)snprintf(uw, sizeof(uw),
					    "usage: swmtool %s ", one[w]);
					ok = run_log("ad8", NULL, NULL, aw) ==
					    2 && usage_one("ad8", uw);
				}
				aw[1] = w_add;
				aw[2] = (char *)"marco";
				aw[3] = NULL;
				ok = ok && run_log("ad0", NULL, NULL, aw) ==
				    2 && logged("ad0", "usage: swmtool add ") &&
				    !logged_quiet("ad0", "swmtool open");
				/* open's and close's user: empty, refused. */
				aw[2] = (char *)"";
				aw[1] = (char *)"close";
				ok = ok && run_log("ad6", NULL, NULL, aw) ==
				    2 && logged("ad6",
				    "usage: swmtool close <user>\n");
				aw[1] = (char *)"open";
				ok = ok && run_log("ad7", NULL, NULL, aw) ==
				    2 && logged("ad7",
				    "usage: swmtool open ") &&
				    !logged_quiet("ad7", "swmtool close");
				/* unlock with no user: its usage alone. */
				aw[1] = (char *)"unlock";
				aw[2] = NULL;
				ok = ok && run_log("ad8", NULL, NULL, aw) ==
				    2 && logged("ad8", "usage: swmtool "
				    "unlock") && !logged_quiet("ad8",
				    "swmtool add") &&
				    !logged_quiet("ad8", "swmtool share");
				/* Past --point's shift: still open's line. */
				aw[1] = (char *)"open";
				aw[2] = w_point;
				aw[3] = (char *)"1";
				aw[4] = (char *)"--session";
				aw[5] = (char *)"vm1";
				aw[6] = (char *)"marco";
				aw[7] = NULL;
				ok = ok && run_log("ad9", NULL, NULL, aw) ==
				    2 && logged("ad9", "usage: swmtool open ");
				aw[1] = w_add;
				aw[2] = (char *)"marco";
				aw[3] = (char *)"htop";
				for (w = 0; ok && w < 4; w++) {
					aw[4] = (char *)bad[w];
					aw[5] = NULL;
					ok = run_log("ad1", NULL, NULL, aw) ==
					    2 && logged("ad1", "not package");
				}
				aw[1] = w_add;
				aw[2] = w_repo;
				aw[3] = (char *)"ftp://mirror.lan/x";
				aw[4] = (char *)"marco";
				aw[5] = (char *)"htop";
				aw[6] = NULL;
				ok = ok && run_log("ad2", NULL, NULL, aw) ==
				    2 && logged("ad2", "usage: swmtool add");
				at("pwad", pf, sizeof(pf));
				aw[2] = w_esp;
				aw[3] = (char *)"/dev/null";
				aw[4] = w_passwords;
				aw[5] = pf;
				aw[6] = (char *)"marco";
				aw[7] = (char *)"htop";
				aw[8] = NULL;
				/*
				 * As root, no swmdata open: add opens it,
				 * but a password file not the user's one
				 * line, or none and no terminal, refused
				 * before anything mounts.
				 */
				puts_to(pf, "marcob cherry12\n", 0600);
				ok = ok && run_log("ad3", NULL, NULL, aw) ==
				    1 && logged("ad3", geteuid() != 0 ?
				    "root only" : "not one line of user's") &&
				    !logged_quiet("ad3", "marcob");
				puts_to(pf, "marco banana12\nmarco x\n", 0600);
				ok = ok && run_log("ad4", NULL, NULL, aw) ==
				    1 && logged("ad4", geteuid() != 0 ?
				    "root only" : "not one line of user's");
				if (geteuid() != 0)
					ok = ok && !logged_quiet("ad4",
					    "--passwords");
				/* No --passwords, and stdin no terminal. */
				aw[4] = (char *)"marco";
				aw[5] = (char *)"htop";
				aw[6] = NULL;
				if ((fd0 = dup(STDIN_FILENO)) < 0 ||
				    (nul = open("/dev/null", O_RDONLY)) < 0 ||
				    dup2(nul, STDIN_FILENO) < 0 ||
				    close(nul) != 0)
					err(1, "stdin");
				ok = ok && run_log("ad5", NULL, NULL, aw) ==
				    1 && logged("ad5", geteuid() != 0 ?
				    "root only" : "no terminal to ask on");
				if (dup2(fd0, STDIN_FILENO) < 0 ||
				    close(fd0) != 0)
					err(1, "stdin back");
				/* Refused so, nothing is mounted after. */
				ok = ok && !logged_quiet("ad3", "mount ") &&
				    !logged_quiet("ad4", "mount ") &&
				    !logged_quiet("ad5", "mount ");
				explicit_bzero(pf, sizeof(pf));
			}
			if (ok)
				PASS();
			else
				FAILM("taken, or root not first");

			/*
			 * preboot passwd off a byol box (the stick), as
			 * root: byol's ESP looked for first, "byol only",
			 * before the root's LUKS or a password.
			 */
			TEST("swmtool preboot passwd off a byol box: byol "
			    "only, nothing asked");
			{
				char	*pv[5];

				pv[0] = mine;
				pv[1] = (char *)"preboot";
				pv[2] = (char *)"passwd";
				pv[3] = (char *)"marco";
				pv[4] = NULL;
				ok = run_log("pb0", NULL, NULL, pv) == 1 &&
				    logged("pb0", geteuid() != 0 ?
				    "preboot passwd: as root" :
				    "no byol ESP; byol only") &&
				    !logged_quiet("pb0", "cmdline") &&
				    !logged_quiet("pb0", "assword now");
			}
			if (byol_here("/"))
				SKIPM("this box is a byol box");
			else if (ok)
				PASS();
			else
				FAILM("LUKS or password before byol's ESP");

			/*
			 * A dispatcher with no subcommand, or a bad one: one
			 * line of its subcommands; a bad word of a known one:
			 * that one's line alone.  No parentheses.
			 */
			TEST("swmtool vm, ct, preboot, fill, place, firmware, "
			    "totp: one usage line");
			{
				static const char *const	uw[][4] = {
				    { "preboot", NULL, NULL,
				    "usage: swmtool preboot "
				    "make|passwd|tpm ..." },
				    { "preboot", "bogus", NULL,
				    "usage: swmtool preboot "
				    "make|passwd|tpm ..." },
				    { "preboot", "tpm", NULL,
				    "usage: swmtool preboot tpm on " },
				    { "preboot", "tpm", "bogus",
				    "usage: swmtool preboot tpm on " },
				    { "vm", NULL, NULL,
				    "usage: swmtool vm start|stop|" },
				    { "vm", "image", "bogus",
				    "usage: swmtool vm image list " },
				    { "ct", NULL, NULL,
				    "usage: swmtool ct start|stop|" },
				    { "ct", "list", "-x",
				    "usage: swmtool ct list [-v] [-a]" },
				    { "fill", NULL, NULL,
				    "usage: swmtool fill root|byol|" },
				    { "fill", "byol-lan0", NULL,
				    "usage: swmtool fill byol-lan0 <mnt>" },
				    { "place", NULL, NULL,
				    "usage: swmtool place init|show|" },
				    { "place", "show", NULL,
				    "usage: swmtool place show " },
				    { "firmware", "bogus", NULL,
				    "usage: swmtool firmware "
				    "scan|refresh ..." },
				    { "totp", NULL, NULL,
				    "usage: swmtool totp on | off " } };
				char	*uv2[5];
				size_t	 w;

				uv2[0] = mine;
				for (w = 0, ok = 1; ok && w < sizeof(uw) /
				    sizeof(uw[0]); w++) {
					uv2[1] = (char *)uw[w][0];
					uv2[2] = (char *)uw[w][1];
					uv2[3] = uw[w][1] != NULL ?
					    (char *)uw[w][2] : NULL;
					uv2[4] = NULL;
					/* tpm's words past its root check. */
					if (strcmp(uw[w][0], "preboot") == 0 &&
					    uv2[3] != NULL && geteuid() != 0)
						continue;
					ok = run_log("us0", NULL, NULL, uv2) ==
					    2 && usage_one("us0", uw[w][3]);
				}
			}
			if (ok)
				PASS();
			else
				FAILM("several lines, or not the subcommand's");
		}
	}
}

/*
 * The uplink a byol install went out on (fill_uplink_wired, swmtool fill
 * byol-lan0), on a fake /proc/net/route and /sys/class/net: wired is the
 * default route's link, Ethernet, no radio, not a bridge; its MAC kept.
 */
static void
byol_uplink(struct built *b)
{
	static const char	hdr[] = "Iface\tDestination\tGateway \tFlags\t"
	    "RefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n";
	static const char *const	nics[][3] = {
		/* name, type, what else it has */
		{ "eth0", "1", NULL },
		{ "wlan0", "1", "wireless" },
		{ "wlp1s0", "1", "phy80211" },
		{ "br0", "1", "bridge" },
		{ "tun0", "65534", NULL },
		{ "eth1", "1", NULL },
	};
	static const struct {
		const char	*what;
		const char	*routes;	/* after the header */
		int		 rc;
		const char	*ifn;
		const char	*mac;
	} cases[] = {
		{ "byol uplink: wired, the lowest metric's default route",
		  "wlan0\t00000000\t0101A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n"
		  "eth0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
		  "eth0\t00000000\t0101A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n",
		  1, "eth0", "52:54:00:12:34:56" },
		{ "byol uplink: Wi-Fi (wireless), none",
		  "wlan0\t00000000\t0101A8C0\t0003\t0\t0\t50\t00000000\t0\t0\t0\n"
		  "eth0\t00000000\t0101A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n",
		  0, "wlan0", NULL },
		{ "byol uplink: Wi-Fi (phy80211 alone), none",
		  "wlp1s0\t00000000\t0101A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n",
		  0, "wlp1s0", NULL },
		{ "byol uplink: a bridge, none",
		  "br0\t00000000\t0101A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n",
		  0, "br0", NULL },
		{ "byol uplink: not Ethernet (a tun), none",
		  "tun0\t00000000\t0101A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n",
		  0, "tun0", NULL },
		{ "byol uplink: no default route (a down one alone), none",
		  "eth0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
		  "eth0\t00000000\t0101A8C0\t0002\t0\t0\t0\t00000000\t0\t0\t0\n",
		  0, "", NULL },
		{ "byol uplink: a MAC that is no MAC, refused",
		  "eth1\t00000000\t0101A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n",
		  -1, "eth1", NULL },
	};
	char		 p[800], route[600], net[600], mac[18], ifn[16], *s;
	size_t		 i;
	int		 rc;

	(void)b;
	at("up/net", net, sizeof(net));
	at("up/route", route, sizeof(route));
	for (i = 0; i < sizeof(nics) / sizeof(nics[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", net, nics[i][0]);
		(void)mkdirs(p, 0755);
		(void)snprintf(p, sizeof(p), "%s/%s/type", net, nics[i][0]);
		puts_to(p, nics[i][1], 0644);
		(void)snprintf(p, sizeof(p), "%s/%s/address", net, nics[i][0]);
		puts_to(p, strcmp(nics[i][0], "eth1") == 0 ? "52:54:00:zz:34:56\n"
		    : "52:54:00:12:34:56\n", 0644);
		if (nics[i][2] != NULL) {
			(void)snprintf(p, sizeof(p), "%s/%s/%s", net,
			    nics[i][0], nics[i][2]);
			(void)mkdir(p, 0755);
		}
	}
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		TEST(cases[i].what);
		if (asprintf(&s, "%s%s", hdr, cases[i].routes) < 0)
			err(1, "asprintf");
		puts_to(route, s, 0644);
		free(s);
		memset(mac, 0, sizeof(mac));
		rc = fill_uplink_wired(route, net, mac, sizeof(mac), ifn,
		    sizeof(ifn));
		if (rc == cases[i].rc && strcmp(ifn, cases[i].ifn) == 0 &&
		    (cases[i].mac == NULL ? mac[0] == '\0' :
		    strcmp(mac, cases[i].mac) == 0))
			PASS();
		else
			FAILM(ifn);
	}
	TEST("byol uplink: no route file, said");
	at("up/none", route, sizeof(route));
	if (fill_uplink_wired(route, net, mac, sizeof(mac), ifn,
	    sizeof(ifn)) == -1)
		PASS();
	else
		FAILM("read");
}

/* The MAC of vmupd_run's dc0, the uplink. */
#define VMUPD_MAC	"02:00:00:00:0a:01"

/* vmupd_run's update's sessions: none here. */
static int
vmupd_sessions(void *arg)
{
	(void)arg;
	return (0);
}

/* vmupd_root's vm user: none, swmtool vm's, an owner's own. */
#define VMUPD_NONE	0
#define VMUPD_OURS	1
#define VMUPD_OWNER	2

/*
 * A byol root at dir/<name> as an install before swmtool vm left it: its
 * login user alice in kvm and wheel.  With vm VMUPD_OURS, swmtool vm's
 * and swmtool ct's users too; VMUPD_OWNER, an owner's own vm (uid 1001, a
 * shell, not in kvm) and swmtool ct's.  With lan0, a lan0 of another NIC
 * and a bridge.conf of the user's; with bc, bridge.conf bc.
 */
static int
vmupd_root(const char *name, int vm, int lan0, const char *bc)
{
	static const char *const	 pw[] = { "",
	    "vm:x:999:999::" VM_DIR ":/sbin/nologin\n"
	    "ct:x:998:998::" CT_DIR ":/sbin/nologin\n",
	    "vm:x:1001:1001::/home/vm:/bin/sh\n"
	    "ct:x:998:998::" CT_DIR ":/sbin/nologin\n" };
	static const char *const	 kvm[] = { "alice", "alice,vm",
	    "alice" };
	static const char *const	 gid[] = { "", "999:\nct:x:998",
	    "1001:\nct:x:998" };
	char				 r[600], p[1300], t[512];
	uint8_t				*defs;
	size_t				 len;

	at(name, r, sizeof(r));
	(void)snprintf(p, sizeof(p), "rm -rf '%s' '%s.wl'", r, r);
	if (system(p) != 0 || snprintf(p, sizeof(p), "%s/etc", r) < 0 ||
	    mkdirs(p, 0755) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/etc/passwd", r);
	(void)snprintf(t, sizeof(t), "root:x:0:0:root:/root:/bin/sh\n"
	    "alice:x:1000:1000::/home/alice:/bin/bash\n%s", pw[vm]);
	puts_to(p, t, 0644);
	(void)snprintf(p, sizeof(p), "%s/etc/group", r);
	(void)snprintf(t, sizeof(t), "root:x:0:\nwheel:x:4:alice\n"
	    "kvm:x:24:%s\nalice:x:1000:\n%s%s%s", kvm[vm],
	    vm != VMUPD_NONE ? "vm:x:" : "", gid[vm],
	    vm != VMUPD_NONE ? ":\n" : "");
	puts_to(p, t, 0644);
	(void)snprintf(p, sizeof(p), "%s/etc/shadow", r);
	(void)snprintf(t, sizeof(t), "root:*:20000::::::\nalice:*:20000::::::\n"
	    "%s%s", vm != VMUPD_NONE ? "vm:!:20000::::::\n" : "",
	    vm != VMUPD_NONE ? "ct:!:20000::::::\n" : "");
	puts_to(p, t, 0600);
	(void)snprintf(p, sizeof(p), "%s/etc/gshadow", r);
	(void)snprintf(t, sizeof(t), "root:::\nwheel:::alice\nkvm:::%s\n"
	    "alice:!::\n%s%s", kvm[vm], vm != VMUPD_NONE ? "vm:!::\n" : "",
	    vm != VMUPD_NONE ? "ct:!::\n" : "");
	puts_to(p, t, 0600);
	/* The host's useradd's defaults, as Void's root has them. */
	if ((defs = slurp("/etc/login.defs", &len)) != NULL) {
		(void)snprintf(p, sizeof(p), "%s/etc/login.defs", r);
		puts_to(p, (const char *)defs, 0644);
		free(defs);
	}
	if (lan0) {
		(void)snprintf(p, sizeof(p), "%s/etc/sv/dhcpcd", r);
		if (mkdirs(p, 0755) != 0)
			return (-1);
		(void)snprintf(p, sizeof(p), "%s/etc/sv/dhcpcd/lan0", r);
		puts_to(p, "02:00:00:00:0b:02\n", 0644);
		bc = "allow br9\n";
	}
	if (bc != NULL) {
		(void)snprintf(p, sizeof(p), "%s/etc/qemu", r);
		if (mkdirs(p, 0755) != 0)
			return (-1);
		(void)snprintf(p, sizeof(p), "%s/etc/qemu/bridge.conf", r);
		puts_to(p, bc, 0644);
	}
	return (0);
}

/*
 * The update's swmtool vm steps (plan_byol_update's: lan0, the build
 * range and the ct user) run on dir/<name> as swmtool update runs them,
 * by swmtool-test, in a child's mount and net namespace: a veth dc0
 * (VMUPD_MAC) the default route's link, wired, or with wifi a radio's
 * (its sysfs one with wireless); the host's /usr bound read-only in the
 * root, its /bin, /sbin, /lib, /lib64 as the host has them, for the
 * chroot's useradd.
 * The steps' output in dir/<name>.out.  0, or -1.
 */
static int
vmupd_run(const char *name, int wifi)
{
	static const char *const	 tops[] = { "bin", "sbin", "lib",
	    "lib64" };
	struct plan			 up, sub;
	struct stat			 sb;
	char				 r[600], p[1300], top[16], lk[600];
	char				 tool[600], out[640];
	ssize_t				 n;
	size_t				 i, k;
	pid_t				 pid;
	int				 st, fd;

	at(name, r, sizeof(r));
	(void)snprintf(out, sizeof(out), "%s.out", r);
	(void)snprintf(tool, sizeof(tool), "%s/swmtool-test", bindir);
	(void)fflush(stdout);
	if ((pid = fork()) < 0)
		return (-1);
	if (pid == 0) {
		if (unshare(CLONE_NEWNS | CLONE_NEWNET) != 0 ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
		    mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
		    system("ip link set lo up && ip link add dc0 address "
		    VMUPD_MAC " type veth peer name ds0 && "
		    "ip link set ds0 up && ip link set dc0 up && "
		    "ip addr add 10.9.0.2/24 dev dc0 && "
		    "ip route add default via 10.9.0.1 dev dc0") != 0)
			_exit(2);
		if (wifi) {
			(void)snprintf(p, sizeof(p), "%s.wl/wireless", r);
			if (mkdirs(p, 0755) != 0)
				_exit(2);
			(void)snprintf(p, sizeof(p), "%s.wl/type", r);
			puts_to(p, "1\n", 0644);
			(void)snprintf(p, sizeof(p), "%s.wl/address", r);
			puts_to(p, VMUPD_MAC "\n", 0644);
			(void)snprintf(p, sizeof(p), "%s.wl", r);
			if (mount(p, "/sys/class/net/dc0", NULL, MS_BIND,
			    NULL) != 0)
				_exit(2);
		}
		(void)snprintf(p, sizeof(p), "%s/usr", r);
		if (mkdirs(p, 0755) != 0 || mount("/usr", p, NULL, MS_BIND |
		    MS_REC, NULL) != 0 || mount(NULL, p, NULL, MS_REMOUNT |
		    MS_BIND | MS_RDONLY, NULL) != 0)
			_exit(2);
		for (i = 0; i < sizeof(tops) / sizeof(tops[0]); i++) {
			(void)snprintf(top, sizeof(top), "/%s", tops[i]);
			(void)snprintf(p, sizeof(p), "%s/%s", r, tops[i]);
			if (lstat(top, &sb) != 0)
				continue;
			if (S_ISLNK(sb.st_mode)) {
				if ((n = readlink(top, lk, sizeof(lk) - 1)) <
				    0)
					_exit(2);
				lk[n] = '\0';
				if (symlink(lk, p) != 0 && errno != EEXIST)
					_exit(2);
			} else if (mkdirs(p, 0755) != 0 || mount(top, p, NULL,
			    MS_BIND | MS_REC, NULL) != 0 || mount(NULL, p,
			    NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0)
				_exit(2);
		}
		if (plan_byol_update("/dev/null", r, tool, dir, vmupd_sessions,
		    NULL, &up) != 0)
			_exit(2);
		for (k = 0; k < up.n && strcmp(up.step[k].desc,
		    "Bridging uplink as lan0") != 0; k++)
			;
		if (k + 2 >= up.n || strcmp(up.step[k + 1].desc,
		    "Laying VM build range") != 0 || strcmp(up.step[k + 2].desc,
		    "Creating ct user") != 0)
			_exit(2);
		memset(&sub, 0, sizeof(sub));
		sub.step = up.step + k;
		sub.n = 3;
		if ((fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		    0644)) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
			_exit(2);
		_exit(plan_execute(&sub) == 0 ? 0 : 1);
	}
	return (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : -1);
}

/*
 * dir/<name>'s files the update's swmtool vm steps may write, each in
 * full or "-" when not there, into a malloc'd string.
 */
static char *
vmupd_snap(const char *name)
{
	static const char *const	 files[] = { "etc/passwd",
	    "etc/group", "etc/shadow", "etc/gshadow", "etc/sv/dhcpcd/lan0",
	    "etc/qemu/bridge.conf" };
	char				 p[1300], *s = NULL, *t;
	uint8_t				*got;
	size_t				 i, len;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", dir_of(name), files[i]);
		got = slurp(p, &len);
		if (asprintf(&t, "%s== %s\n%s", s != NULL ? s : "", files[i],
		    got != NULL ? (char *)got : "-\n") < 0)
			err(1, "asprintf");
		free(got);
		free(s);
		s = t;
	}
	return (s);
}

/* dir/<name>/<rel>'s words are want; NULL: it is not there. */
static int
vmupd_is(const char *name, const char *rel, const char *want)
{
	char	 p[1300];
	uint8_t	*got;
	size_t	 len;
	int	 ok;

	(void)snprintf(p, sizeof(p), "%s/%s", name, rel);
	if (want == NULL)
		return (absent(p));
	(void)snprintf(p, sizeof(p), "%s/%s", dir_of(name), rel);
	if ((got = slurp(p, &len)) == NULL)
		return (0);
	ok = len == strlen(want) && memcmp(got, want, len) == 0;
	free(got);
	return (ok);
}

/*
 * dir/<name> has user as useradd makes it: a system one (uid under 1000),
 * home its home, no shell.
 */
static int
vmupd_user(const char *name, const char *user, const char *home)
{
	char		 p[1300], want[300], tail[300], *line, *end;
	uint8_t		*pw;
	size_t		 len, tn;
	unsigned long	 uid;
	int		 ok = 0;

	(void)snprintf(p, sizeof(p), "%s/etc/passwd", dir_of(name));
	pw = slurp(p, &len);
	(void)snprintf(want, sizeof(want), "\n%s:x:", user);
	(void)snprintf(tail, sizeof(tail), "::%s:/sbin/nologin", home);
	tn = strlen(tail);
	if (pw != NULL &&
	    (line = strstr((char *)pw, want)) != NULL &&
	    (uid = strtoul(line + strlen(want), &end, 10)) < 1000 &&
	    end != line + strlen(want) && *end == ':' &&
	    (line = strchr(line + 1, '\n')) != NULL &&
	    (size_t)(line - (char *)pw) >= tn &&
	    strncmp(line - tn, tail, tn) == 0)
		ok = 1;
	free(pw);
	return (ok);
}

/*
 * dir/<name> has swmtool ct's user, and no vm user: none made, kvm
 * alice's alone.
 */
static int
vmupd_users(const char *name)
{
	char	 p[1300];
	uint8_t	*pw, *gr;
	size_t	 len;
	int	 ok;

	(void)snprintf(p, sizeof(p), "%s/etc/passwd", dir_of(name));
	pw = slurp(p, &len);
	(void)snprintf(p, sizeof(p), "%s/etc/group", dir_of(name));
	gr = slurp(p, &len);
	ok = pw != NULL && gr != NULL &&
	    strstr((char *)pw, "\n" VM_USER ":") == NULL &&
	    strstr((char *)gr, "\nkvm:x:24:alice\n") != NULL &&
	    vmupd_user(name, CT_USER, CT_DIR);
	free(pw);
	free(gr);
	return (ok);
}

/*
 * byol's update on a box from before swmtool vm: the ct user, no
 * vm user, and on a wired uplink lan0 (its MAC; no bridge.conf:
 * qemu-bridge-helper allows no user a tap), once; a Wi-Fi uplink no
 * lan0; a box with them left as it is; a box with our vm user, no lan0
 * (an update with no wired uplink), lan0 on a wired one, once, the vm
 * user kept; an owner's bridge.conf kept as it is; an owner's own vm
 * user kept, lan0 laid.
 */
static void
byol_vm_update(struct built *b)
{
	static const char *const	 names[] = {
	    "byol vm update: a box from before swmtool vm: ct user, no vm, lan0",
	    "byol vm update: a second update changes nothing",
	    "byol vm update: a Wi-Fi uplink: ct user, no vm, no lan0",
	    "byol vm update: a box with vm and lan0: unchanged",
	    "byol vm update: a box with vm, no lan0, wired: lan0 laid",
	    "byol vm update: then a second update changes nothing",
	    "byol vm update: an owner's bridge.conf: kept, lan0 not allowed",
	    "byol vm update: an owner's vm user: lan0, the user kept"
	};
	char				*s1, *s2;
	size_t				 i;
	int				 ok;

	(void)b;
	if (geteuid() != 0) {
		for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			TEST(names[i]);
			SKIPM("needs root (namespaces, chroot)");
		}
		return;
	}
	TEST(names[0]);
	ok = vmupd_root("vu-old", VMUPD_NONE, 0, NULL) == 0 &&
	    vmupd_run("vu-old", 0) == 0 &&
	    vmupd_users("vu-old") &&
	    vmupd_is("vu-old", "etc/sv/dhcpcd/lan0", VMUPD_MAC "\n") &&
	    vmupd_is("vu-old", "etc/qemu/bridge.conf", NULL);
	if (ok)
		PASS();
	else {
		show_log("vu-old.out");
		FAILM("no ct user, a vm user, or no lan0");
	}

	TEST(names[1]);
	s1 = vmupd_snap("vu-old");
	ok = vmupd_run("vu-old", 0) == 0;
	s2 = vmupd_snap("vu-old");
	ok = ok && strcmp(s1, s2) == 0;
	free(s1);
	free(s2);
	if (ok)
		PASS();
	else {
		show_log("vu-old.out");
		FAILM("changed");
	}

	TEST(names[2]);
	ok = vmupd_root("vu-wl", VMUPD_NONE, 0, NULL) == 0 &&
	    vmupd_run("vu-wl", 1) == 0 &&
	    vmupd_users("vu-wl") &&
	    vmupd_is("vu-wl", "etc/sv/dhcpcd/lan0", NULL) &&
	    vmupd_is("vu-wl", "etc/qemu/bridge.conf", NULL);
	if (ok)
		PASS();
	else {
		show_log("vu-wl.out");
		FAILM("no ct user, a vm user, or a lan0");
	}

	TEST(names[3]);
	ok = vmupd_root("vu-has", VMUPD_OURS, 1, NULL) == 0;
	s1 = vmupd_snap("vu-has");
	ok = ok && vmupd_run("vu-has", 0) == 0;
	s2 = vmupd_snap("vu-has");
	ok = ok && strcmp(s1, s2) == 0;
	free(s1);
	free(s2);
	if (ok)
		PASS();
	else {
		show_log("vu-has.out");
		FAILM("changed");
	}

	/* Our vm user, no lan0 (an update with no wired uplink): lan0. */
	TEST(names[4]);
	ok = vmupd_root("vu-nl", VMUPD_OURS, 0, NULL) == 0;
	s1 = vmupd_snap("vu-nl");
	ok = ok && vmupd_run("vu-nl", 0) == 0 &&
	    vmupd_is("vu-nl", "etc/sv/dhcpcd/lan0", VMUPD_MAC "\n") &&
	    vmupd_is("vu-nl", "etc/qemu/bridge.conf", NULL);
	s2 = vmupd_snap("vu-nl");
	/* The users' files, before lan0's in the snap, as they were. */
	i = (size_t)(strstr(s1, "== etc/sv/dhcpcd/lan0") - s1);
	ok = ok && strncmp(s1, s2, i + strlen("== etc/sv/dhcpcd/lan0")) == 0;
	free(s1);
	if (ok)
		PASS();
	else {
		show_log("vu-nl.out");
		FAILM("no lan0, or the user changed");
	}

	TEST(names[5]);
	ok = vmupd_run("vu-nl", 0) == 0;
	s1 = vmupd_snap("vu-nl");
	ok = ok && strcmp(s1, s2) == 0;
	free(s1);
	free(s2);
	if (ok)
		PASS();
	else {
		show_log("vu-nl.out");
		FAILM("changed");
	}

	/* An owner's bridge.conf: its lines kept, lan0 not allowed. */
	TEST(names[6]);
	ok = vmupd_root("vu-bc", VMUPD_NONE, 0, "allow br9\n# mine\n"
	    "allow br1") == 0 && vmupd_run("vu-bc", 0) == 0 &&
	    vmupd_users("vu-bc") &&
	    vmupd_is("vu-bc", "etc/sv/dhcpcd/lan0", VMUPD_MAC "\n") &&
	    vmupd_is("vu-bc", "etc/qemu/bridge.conf",
	    "allow br9\n# mine\nallow br1");
	s1 = vmupd_snap("vu-bc");
	ok = ok && vmupd_run("vu-bc", 0) == 0;
	s2 = vmupd_snap("vu-bc");
	ok = ok && strcmp(s1, s2) == 0;
	free(s1);
	free(s2);
	if (ok)
		PASS();
	else {
		show_log("vu-bc.out");
		FAILM("bridge.conf's lines lost, or lan0 allowed");
	}

	/* An owner's own vm: lan0 laid, the user kept. */
	TEST(names[7]);
	ok = vmupd_root("vu-own", VMUPD_OWNER, 0, NULL) == 0;
	s1 = vmupd_snap("vu-own");
	ok = ok && vmupd_run("vu-own", 0) == 0 &&
	    vmupd_is("vu-own", "etc/sv/dhcpcd/lan0", VMUPD_MAC "\n") &&
	    vmupd_is("vu-own", "etc/qemu/bridge.conf", NULL);
	s2 = vmupd_snap("vu-own");
	/* The users' files, before lan0's in the snap, as they were. */
	i = (size_t)(strstr(s1, "== etc/sv/dhcpcd/lan0") - s1);
	ok = ok && strncmp(s1, s2, i + strlen("== etc/sv/dhcpcd/lan0")) == 0;
	free(s1);
	/* Then a second update: nothing changed. */
	ok = ok && vmupd_run("vu-own", 0) == 0;
	s1 = vmupd_snap("vu-own");
	ok = ok && strcmp(s1, s2) == 0;
	free(s1);
	free(s2);
	if (ok)
		PASS();
	else {
		show_log("vu-own.out");
		FAILM("no lan0, or the user changed");
	}
}

/* byol's sessions laid down, as root. */
static void
byol_laid(struct built *b)
{
	char		 buf[8192], p[600], q[600];
	int		 ok;

	TEST("byol's sessions laid down: roots, disk, homes, share, config");
	if (geteuid() != 0)
		SKIPM("needs root (loop, chown, mounts)");
	else {
		struct install_answer	 ans;
		struct stat		 sb;
		char			*bconf, mnt[1400];
		uint8_t			*got;
		size_t			 glen;

		ok = (bconf = byol_sessions_conf(&ans)) != NULL &&
		    byol_sessions_lay(bconf, &ans) == 0;
		(void)snprintf(buf, sizeof(buf), "the steps failed");
		/* The config, the plan's. */
		at("bs/etc/scrotwmos/swm-wl.conf", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		ok = got != NULL && strcmp((char *)got, bconf) == 0;
		free(got);
		/* Each root filled where it lives, a container's with home. */
		at("bsfill.log", p, sizeof(p));
		got = ok ? slurp(p, &glen) : NULL;
		at("bs", q, sizeof(q));
		(void)snprintf(mnt, sizeof(mnt), "dev-a home %s/srv/dev-a\n"
		    "dev-b nohome %s/mnt\n", q, q);
		ok = got != NULL && strcmp((char *)got, mnt) == 0 &&
		    is("bs/srv/dev-a/filled", S_IFREG);
		free(got);
		/* dev-a's home, its uid's alone, from skel. */
		at("bs/var/lib/scrotwmos/home/dev-a", p, sizeof(p));
		ok = ok && stat(p, &sb) == 0 && sb.st_uid == 500001 &&
		    sb.st_gid == 500001 && (sb.st_mode & 07777) == 0700 &&
		    is("bs/var/lib/scrotwmos/home/dev-a/.bashrc", S_IFREG);
		/*
		 * dev-b's disk: thin, its uid's alone, an xfs its fill wrote
		 * into while mounted, unmounted after.
		 */
		at("bs/var/lib/scrotwmos/vm/dev-b.img", p, sizeof(p));
		ok = ok && stat(p, &sb) == 0 && sb.st_uid == 500002 &&
		    (sb.st_mode & 07777) == 0600 &&
		    sb.st_size == 32LL * (1LL << 30) &&
		    sb.st_blocks * 512 < sb.st_size / 8 &&
		    absent("bs/mnt/filled");
		at("bsmnt", mnt, sizeof(mnt));
		(void)mkdir(mnt, 0755);
		if (ok) {
			char	line[8192];

			(void)snprintf(line, sizeof(line), "mount -o loop,ro "
			    "'%s' '%s' && grep -qx dev-b '%s/filled'; rc=$?; "
			    "umount '%s'; exit $rc", p, mnt, mnt, mnt);
			ok = system(line) == 0;
		}
		/* The share: root's, the group's, setgid and sticky. */
		at("bs/share", p, sizeof(p));
		ok = ok && stat(p, &sb) == 0 && sb.st_uid == 0 &&
		    sb.st_gid == APPLIANCE_SHARE_GID &&
		    (sb.st_mode & 07777) == 03770;
		if (bconf != NULL) {
			free(bconf);
			answer_free(&ans);
		}
		if (ok)
			PASS();
		else
			FAILM(buf);
	}
}

/* As root: swmtool install on a loop disk, and what runs on it. */
static void
install_loop(struct built *b)
{
	char		 buf[8192], p[600], q[600];
	size_t		 n;
	int		 ok, j;

	/*
	 * The worlds' repo the rescue commands bind in and copy: the fake
	 * release's (SWM_OWN_REPO, honoured on a loop device alone).
	 */
	at("rel/" APPLIANCE_REPO_NAME, p, sizeof(p));
	(void)setenv("SWM_OWN_REPO", p, 1);
	at("rel/" APPLIANCE_KERNELS_NAME, p, sizeof(p));
	(void)setenv("SWM_KERNELS", p, 1);
	if (geteuid() != 0) {
		TEST("swmtool install lays the worlds down on a loop disk");
		SKIPM("needs root (loop, cryptsetup, dm-crypt, mounts)");
		return;
	}
	{
		char		 dev[64], log[600], fill[600];
		char		 home[256], mnt[256], smnt[256], store[300];
		char		 img[600];
		char		 cf[4096];
		static const char *const wname[4] = { "ab", "ab", "rescue",
		    "orchid" };
		char		 roots[4][64], homes[2][64];
		uint8_t		 master[3][KEYS_MASTER_LEN];
		uint8_t		 disk[KEYS_DISK_KEY_LEN], key[KEYS_DATA_KEY_LEN];
		uint8_t		 hkey[KEYS_HOME_KEY_LEN];
		uint8_t		 rkey[KEYS_HOME_KEY_LEN];
		uint8_t		*stub, *got;
		struct dmcrypt	 dcs, dci;
		struct keys_config cfg;
		struct stat	 sb;
		uint64_t	 bytes;
		size_t		 slen, glen;
		int		 k, hold, swm_up = 0, named = 0, planted = 0;
		struct timespec	 esp_t;
		int		 kept3 = 1, kept4 = 0, kept5 = 1, kept6 = 1;
		int		 base_loops, base_maps;

		/* What is attached before this half: what it must leave. */
		base_loops = count_loops();
		base_maps = count_maps();
		/* swmtool built with the TEST key, beside this test. */
		(void)snprintf(swmtool, sizeof(swmtool), "%s/swmtool-test",
		    bindir);
		/*
		 * The fill stand-in: a root gets its world's name, sets, own
		 * packages and home word as a mark (no mirror here) and the
		 * directories the packages script makes first, as it makes
		 * them; a home and the share the real fill; fill-bad's root
		 * fails, the install's or the jail's.  Each says a word on its
		 * stdout and one on its stderr, as a fill's xbps does.
		 */
		at("fill", fill, sizeof(fill));
		(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
		    "echo fill-said-this; echo fill-warned-this >&2\n"
		    "case $2 in\n"
		    "root) mkdir -p \"${11}/var/db/xbps/keys\" &&\n"
		    "    echo \"$4\" > \"${11}/own\" &&\n"
		    "    echo \"$6 $7 $8 $9\" > \"${11}/mark\" &&\n"
		    "    chmod 0755 \"${11}\" ;;\n"
		    "jail) mkdir -p \"${11}/var/db/xbps/keys\" &&\n"
		    "    echo \"$6 $7 $8 $9 jail\" > \"${11}/mark\" &&\n"
		    "    chmod 0755 \"${11}\" ;;\n"
		    "home|share|kernels) exec '%s' fill \"$2\" \"$3\" "
		    "\"$4\" ;;\n"
		    "check) exit 0 ;;\n"
		    "*) exit 2 ;;\n"
		    "esac\n", swmtool);
		puts_to(fill, buf, 0755);
		/* fill-nopkg: its check finds a package no repository has. */
		at("fill-nopkg", q, sizeof(q));
		(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
		    "[ \"$2\" = check ] || exec '%s' \"$@\"\n"
		    "echo \"ERROR: Package 'nosuchpkg' not found in repository "
		    "pool.\" >&2\n"
		    "echo missing nosuchpkg\n"
		    "exit 1\n", fill);
		puts_to(q, buf, 0755);
		at("fill-bad", q, sizeof(q));
		puts_to(q, "#!/bin/sh\ncase \"$2\" in root|jail) exit 1;; esac\n"
		    "exit 0\n", 0755);
		/* fill-hold: says it runs, then holds its image till killed. */
		at("hold.ready", p, sizeof(p));
		(void)snprintf(buf, sizeof(buf), "#!/bin/sh\n"
		    "[ \"$2\" = check ] && exit 0\n"
		    "touch '%s' && exec sleep 600\n", p);
		at("fill-hold", q, sizeof(q));
		puts_to(q, buf, 0755);

		/* Each refusal before the disk leaves it zeros. */
		TEST("refused before the disk: the disk is left as it was");
		/* Fixtures first: an err() after loop_disk leaks nothing. */
		passwords_at("pw", 0600, 0);
		passwords_at("pwbad", 0600, 1);
		passwords_at("pw644", 0644, 0);
		release_at("relbad", 1);
		ok = loop_disk("d0.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			/* A swap of its own: auto is this machine's RAM. */
			answer_at("i.conf", "us", dev, "UTC", REPO,
			    "swap = 512M\n");
			answer_at("ide.conf", "fr", dev, "UTC", REPO,
			    "swap = 512M\n");
			ok = install("i.conf", "pwbad", "rel", "fill",
			    "l0", 0) == INSTALL_EXIT_UNWRITTEN &&
			    untouched(dev) &&
			    logged("l0", "password 4 refused: 1-") &&
			    install("i.conf", "pw644", "rel", "fill",
			    "l1", 0) == INSTALL_EXIT_UNWRITTEN &&
			    untouched(dev) && logged("l1", "mode 0600") &&
			    install("ide.conf", "pw", "rel", "fill",
			    "l2", 0) == INSTALL_EXIT_UNWRITTEN &&
			    untouched(dev) &&
			    logged("l2", "install media has no such layout") &&
			    install("i.conf", "pw", "relbad", "fill",
			    "l3", 0) == INSTALL_EXIT_UNWRITTEN &&
			    untouched(dev) &&
			    logged("l3", "not signed by release key") &&
			    install("i.conf", "pw", "rel", "fill-nopkg",
			    "l3p", 0) == INSTALL_EXIT_UNWRITTEN &&
			    untouched(dev) &&
			    logged("l3p", "packages: ab: nosuchpkg not in "
			    "repository; nothing written");
			/* Held by another, the way a mount holds it. */
			if (ok && (hold = open(dev, O_RDONLY | O_EXCL |
			    O_CLOEXEC)) >= 0) {
				ok = install("i.conf", "pw", "rel", "fill",
				    "l3h", 0) == INSTALL_EXIT_UNWRITTEN &&
				    untouched(dev) &&
				    logged("l3h", "kernel holds it");
				(void)close(hold);
			} else
				ok = 0;
			loop_free(dev);
		}
		if (ok)
			PASS();
		else
			FAILM("the disk was touched, taken, or the exit not 3");

		TEST("failed fill: exit 1, disk written; no keys.wrap or stub");
		ok = loop_disk("d1.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			answer_at("i.conf", "us", dev, "UTC", REPO,
			    "swap = 512M\n");
			(void)snprintf(q, sizeof(q), "%sp1", dev);
			at("esp1", mnt, sizeof(mnt));
			(void)mkdir(mnt, 0700);
			ok = install("i.conf", "pw", "rel", "fill-bad",
			    "l4", 0) == 1 && !untouched(dev) && no_mappers() &&
			    logged("l4", "fill (image 0) failed") &&
			    mount(q, mnt, "vfat", MS_RDONLY, NULL) == 0;
			if (ok) {
				(void)snprintf(p, sizeof(p), "%s/keys.wrap",
				    mnt);
				(void)snprintf(img, sizeof(img),
				    "%s/EFI/BOOT/BOOTX64.EFI", mnt);
				ok = access(p, F_OK) != 0 &&
				    access(img, F_OK) != 0;
				(void)umount(mnt);
			}
			loop_free(dev);
		}
		if (ok)
			PASS();
		else
			FAILM("not 1, the disk zeros, or a keys.wrap, a stub "
			    "or a mapping stayed");

		/*
		 * swap_fill = no: partition 2 is made and left as it was --
		 * a mark written there before the install is there after it
		 * (the fill fails, after the format step).  The install
		 * below is the other half: its swap is filled.
		 */
		TEST("swap_fill = no: partition 2 made, left as it was");
		ok = loop_disk("d1n.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			uint8_t	mk[4096], bk[4096];
			int	fd;

			memset(mk, 0x5a, sizeof(mk));
			if ((fd = open(dev, O_RDWR | O_CLOEXEC)) >= 0) {
				ok = pwrite(fd, mk, sizeof(mk), (off_t)(P2_AT +
				    SWAP_MARK)) == (ssize_t)sizeof(mk) &&
				    fsync(fd) == 0;
				(void)close(fd);
			} else
				ok = 0;
			answer_at("nfr.conf", "us", dev, "UTC", REPO,
			    "allow_hotplug = yes\nswap = 512M\n"
			    "swap_fill = no\n");
			(void)snprintf(q, sizeof(q), "%sp2", dev);
			ok = ok && install("nfr.conf", "pw", "rel", "fill-bad",
			    "l4n", 0) == 1 &&
			    logged("l4n", "Formatting: boot, 512 MiB "
			    "swap... done.\n") &&
			    logged("l4n", "fill (image 0) failed") &&
			    part_bytes(q, &bytes) == 0 && bytes == 512 * MIB &&
			    (fd = open(q, O_RDONLY | O_CLOEXEC)) >= 0;
			if (ok) {
				ok = pread(fd, bk, sizeof(bk),
				    (off_t)SWAP_MARK) == (ssize_t)sizeof(bk) &&
				    memcmp(mk, bk, sizeof(mk)) == 0;
				(void)close(fd);
			}
			loop_free(dev);
		}
		if (ok)
			PASS();
		else
			FAILM("the swap was written, or the install failed");

		TEST("swmtool install lays the worlds down on a loop disk");
		ok = loop_disk("d2.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			mode_t	om;

			answer_at("i.conf", "us", dev, "UTC", REPO,
			    "allow_hotplug = yes\nswap = 512M\n");
			nic_sys("nicbox");
			/* The modes it lays are its own, not its caller's. */
			om = umask(077);
			ok = install_log("i.conf", "pw", "rel", "fill", "l5",
			    0, "t5") == 0;
			(void)umask(om);
			(void)unsetenv("SWM_SYS");
			/* --batch: dom0's TOTP codes not offered, said. */
			ok = ok && no_mappers() &&
			    logged("l5", "SWM_RELEASE: test hook") &&
			    logged("l5", "SWM_FILL: test hook") &&
			    logged("l5", "SWM_SYS: test hook: the box") &&
			    logged("l5", "totp: no tty; codes not offered");
		}
		if (ok)
			PASS();
		else {
			at("l5", log, sizeof(log));
			if ((got = slurp(log, &glen)) != NULL) {
				printf("\n%s", (char *)got);
				free(got);
			}
			FAILM("install failed");
			loop_free(dev);
			return;
		}

		/*
		 * --log: every tool's words (the fills', here) are in the
		 * log, 0600, and not on swmtool's own output, which keeps its
		 * steps and its "filling" lines.
		 */
		TEST("--log: the tools' output in it, the steps on the screen");
		at("t5", log, sizeof(log));
		ok = stat(log, &sb) == 0 && (sb.st_mode & 07777) == 0600 &&
		    logged("t5", "fill-said-this\n") &&
		    logged("t5", "fill-warned-this\n") &&
		    !logged_quiet("l5", "fill-said-this") &&
		    !logged_quiet("l5", "fill-warned-this") &&
		    logged("l5", "Formatting: boot, 512 MiB swap, "
		    "random fill") &&
		    logged("l5", "Installing image 1 of 8... ");
		if (ok)
			PASS();
		else
			FAILM("a tool's words on the screen, or not logged");

		TEST("swap: partition 2, 512 MiB, filled with ciphertext");
		(void)snprintf(q, sizeof(q), "%sp2", dev);
		ok = part_bytes(q, &bytes) == 0 && bytes == 512 * MIB &&
		    !zeros_at(q, 0) && !zeros_at(q, 256 * MIB);
		if (ok)
			PASS();
		else
			FAILM("swap is missing, the wrong size, or zeros");

		/* Read it back the way the stub and the dom0 do. */
		(void)snprintf(q, sizeof(q), "%sp1", dev);
		at("esp", mnt, sizeof(mnt));
		(void)mkdir(mnt, 0700);
		TEST("the ESP: the stub at \\EFI\\BOOT\\BOOTX64.EFI, keys.wrap");
		at("rel/" APPLIANCE_STUB, p, sizeof(p));
		(void)snprintf(img, sizeof(img), "%s/EFI/BOOT/BOOTX64.EFI",
		    mnt);
		ok = mount(q, mnt, "vfat", MS_RDONLY, NULL) == 0 &&
		    (stub = slurp(p, &slen)) != NULL &&
		    (got = slurp(img, &glen)) != NULL && slen == glen &&
		    memcmp(stub, got, slen) == 0;
		(void)snprintf(p, sizeof(p), "%s/keys.wrap", mnt);
		ok = ok && access(p, F_OK) == 0;
		if (ok)
			PASS();
		else
			FAILM("the stub or keys.wrap is wrong");

		/*
		 * Every file and directory on the ESP carries one modify
		 * time, the install's: the store's images carry it too
		 * (checked there).  FAT keeps no finer access time to hold.
		 */
		TEST("every file and directory on the ESP: one time");
		memset(&esp_t, 0, sizeof(esp_t));
		if (ok && one_mtime(mnt, &esp_t, 0) && esp_t.tv_sec % 2 == 0 &&
		    esp_t.tv_nsec == 0)
			PASS();
		else
			FAILM("an ESP entry's time is not the others'");

		TEST("each credential opens its world, its config its own");
		ok = 1;
		for (k = 0; ok && k < 4; k++) {
			int	w = k < 2 ? 0 : k - 1;

			ok = unwrap(mnt, users[k], passes[k], master[w]) ==
			    0;
			n = 0;
			if (ok && (n = (size_t)open_blob(mnt, master[w],
			    KEYS_BLOB_CONFIG, users[k], (uint8_t *)buf,
			    sizeof(buf))) > 0 && keys_config_parse(
			    (uint8_t *)buf, n, &cfg) == 0) {
				ok = cfg.len[KEYS_CONFIG_HOST] == 7 &&
				    memcmp(cfg.f[KEYS_CONFIG_HOST], "orchard",
				    7) == 0;
				/*
				 * Its config names its own root, and a
				 * container world its home, by names made
				 * anew (the later legs open them by these).
				 */
				ok = ok && cfg.len[KEYS_CONFIG_CONF] <
				    sizeof(cf);
				if (ok) {
					memcpy(cf, cfg.f[KEYS_CONFIG_CONF],
					    cfg.len[KEYS_CONFIG_CONF]);
					cf[cfg.len[KEYS_CONFIG_CONF]] = '\0';
					ok = conf_label(cf, "session_image",
					    wname[k], roots[k],
					    sizeof(roots[k])) == 0;
				}
				if (ok && k == 1)
					ok = conf_label(cf, "session_home",
					    wname[k], q, sizeof(q)) == 0 &&
					    strcmp(q, homes[0]) == 0;
				else if (ok && k != 3)
					ok = conf_label(cf, "session_home",
					    wname[k], homes[k / 2],
					    sizeof(homes[0])) == 0;
			} else
				ok = 0;
		}
		/*
		 * Three roots: A and B share one (they switch only the boot
		 * image), rescue's and the decoy's their own; A and B share
		 * one home, and rescue's is another.  The later legs open by
		 * these names, so they run only when all were read.
		 */
		ok = ok && strcmp(roots[0], roots[1]) == 0;
		for (k = 1; ok && k < 4; k++)
			for (j = 1; ok && j < k; j++)
				ok = strcmp(roots[k], roots[j]) != 0;
		ok = ok && strcmp(homes[0], homes[1]) != 0;
		named = ok;
		if (ok)
			PASS();
		else
			FAILM("a slot does not unwrap, or its config is wrong");

		TEST("swmdata opens by the disk key; five thin images");
		(void)snprintf(p, sizeof(p), "%sp3", dev);
		ok = part_bytes(p, &bytes) == 0 &&
		    open_blob(mnt, master[0], KEYS_BLOB_DISK, NULL, disk,
		    sizeof(disk)) == KEYS_DISK_KEY_LEN &&
		    open_blob(mnt, master[0], KEYS_BLOB_HOME, NULL, hkey,
		    sizeof(hkey)) == KEYS_HOME_KEY_LEN &&
		    open_blob(mnt, master[1], KEYS_BLOB_HOME, NULL, rkey,
		    sizeof(rkey)) == KEYS_HOME_KEY_LEN &&
		    dom0_mount(p, disk, "swm", &dcs, smnt, sizeof(smnt)) == 0;
		swm_up = ok;
		(void)umount(mnt);
		if (ok) {
			static const char *const	mark[4] = {
			    "ab shell,firefox htop,mpv home\n",
			    "ab shell,firefox htop,mpv home\n",
			    "rescue shell,rescue  home\n",
			    "orchid shell  nohome\n" };
			static const int		rw[4] = { 0, 0, 1, 2 };
			DIR				*d;
			struct timespec			 at = { 0 }, mt = { 0 };
			struct dirent			*de;

			/*
			 * Thin: each as large as swmdata, holding only what
			 * was written -- a LUKS header, a filesystem's
			 * metadata and log -- far under a 32nd of it; a
			 * thick one holds all of it.
			 */
			bytes = bytes / PROVISION_SECTOR_BYTES *
			    PROVISION_SECTOR_BYTES;
			n = 0;
			(void)snprintf(store, sizeof(store), "%s/images", smnt);
			if ((d = opendir(store)) != NULL) {
				while (ok && (de = readdir(d)) != NULL) {
					/* The share blobs: below. */
					if (de->d_name[0] == '.' ||
					    strlen(de->d_name) ==
					    KEYS_BLOB_NAME_LEN)
						continue;
					n++;
					(void)snprintf(img, sizeof(img),
					    "%s/%s", store, de->d_name);
					ok = stat(img, &sb) == 0 &&
					    (uint64_t)sb.st_size == bytes &&
					    (uint64_t)sb.st_blocks * 512 <
					    bytes / 32;
					if (!ok) {
						printf("\n    %s: %llu of "
						    "%llu MiB written",
						    de->d_name,
						    (unsigned long long)
						    sb.st_blocks / 2048,
						    (unsigned long long)
						    (bytes >> 20));
						break;
					}
					/*
					 * One access and modify time for
					 * all: none says which was made or
					 * filled when.
					 */
					if (n == 1) {
						at = sb.st_atim;
						mt = sb.st_mtim;
					}
					/* And the ESP's: one install time. */
					ok = sb.st_atim.tv_sec == at.tv_sec &&
					    sb.st_atim.tv_nsec == at.tv_nsec &&
					    sb.st_mtim.tv_sec == mt.tv_sec &&
					    sb.st_mtim.tv_nsec == mt.tv_nsec &&
					    mt.tv_sec == esp_t.tv_sec &&
					    mt.tv_nsec == esp_t.tv_nsec;
					if (!ok)
						printf("\n    %s: atime "
						    "%lld.%09ld mtime "
						    "%lld.%09ld, not the "
						    "first image's",
						    de->d_name,
						    (long long)
						    sb.st_atim.tv_sec,
						    sb.st_atim.tv_nsec,
						    (long long)
						    sb.st_mtim.tv_sec,
						    sb.st_mtim.tv_nsec);
				}
				(void)closedir(d);
			}
			ok = ok && n == BASE_IMAGES && named;
			/*
			 * No share: a blob a world all the same, each none.
			 * No swap key (64 bytes, sealed, as the store held
			 * one): the monitor makes one each boot.
			 */
			ok = ok && store_blobs_of(store, KEYS_BLOB_NAME_LEN,
			    KEYS_SHARE_BLOB_LEN + KEYS_BLOB_OVERHEAD) == 3 &&
			    store_blobs_of(store, KEYS_BLOB_NAME_LEN,
			    64 + KEYS_BLOB_OVERHEAD) == 0;
			for (k = 0; ok && k < 3; k++) {
				memset(buf, 1, KEYS_SHARE_BLOB_LEN);
				ok = open_blob(store, master[k],
				    KEYS_BLOB_SHARE, NULL, (uint8_t *)buf,
				    sizeof(buf)) == KEYS_SHARE_BLOB_LEN;
				for (j = 0; ok && j < KEYS_SHARE_BLOB_LEN; j++)
					ok = buf[j] == 0;
			}
			for (k = 0; ok && k < 4; k++) {
				(void)snprintf(img, sizeof(img), "%s/%s", store,
				    roots[k]);
				ok = keys_data_key(master[rw[k]], roots[k],
				    key) == 0 && dom0_mount(img, key, "root",
				    &dci, home, sizeof(home)) == 0;
				if (ok) {
					(void)snprintf(p, sizeof(p), "%s/mark",
					    home);
					got = slurp(p, &glen);
					ok = got != NULL &&
					    strcmp((char *)got, mark[k]) == 0 &&
					    lstat(p, &sb) == 0 &&
					    (sb.st_mode & 07777) == 0644 &&
					    made_0755(home, "var/db/xbps/keys");
					free(got);
					/* Its fill had the release's repo. */
					(void)snprintf(p, sizeof(p), "%s/own",
					    home);
					(void)snprintf(q, sizeof(q),
					    "%s/rel/%s\n", dir,
					    APPLIANCE_REPO_NAME);
					got = ok ? slurp(p, &glen) : NULL;
					ok = got != NULL &&
					    strcmp((char *)got, q) == 0;
					free(got);
					dom0_umount(home, &dci);
				}
			}
		}
		if (ok)
			PASS();
		else
			FAILM("swmdata, an image or a root is wrong (a mode?)");

		/*
		 * The NICs (SWM_SYS, nic_sys): each world's record of the one
		 * with no ROM image, which the monitor's reader opens under
		 * its master and the probe's "no ROM image" finds approved at
		 * install; none of the card with a ROM, which F9 asks at its
		 * first use; the directory root's, 0700, as the monitor opens
		 * it.
		 */
		TEST("the NICs: each world's record of no ROM, none of a ROM");
		{
			struct gpu_rom_id	nid[2];
			struct gpu_rom_rec	rec, seen;
			char			gd[300];
			int			gfd = -1;

			memset(nid, 0, sizeof(nid));
			(void)strlcpy(nid[0].addr, "0000:02:00.0",
			    sizeof(nid[0].addr));
			nid[0].vendor = 0x10ec;
			nid[0].device = 0x8168;
			(void)strlcpy(nid[1].addr, "0000:03:00.0",
			    sizeof(nid[1].addr));
			nid[1].vendor = 0x168c;
			nid[1].device = 0x0042;
			nid[0].subvendor = nid[1].subvendor = 0x1458;
			nid[0].subdevice = nid[1].subdevice = 0xe000;
			memset(&seen, 0, sizeof(seen));
			seen.id = nid[0];
			seen.src = GPU_ROM_SRC_NONE;
			(void)snprintf(gd, sizeof(gd), "%s/%s", smnt,
			    SESSION_GPU_DIR);
			ok = swm_up && named && lstat(gd, &sb) == 0 &&
			    S_ISDIR(sb.st_mode) && sb.st_uid == 0 &&
			    (sb.st_mode & 07777) == 0700 &&
			    (gfd = open(gd, O_RDONLY | O_DIRECTORY |
			    O_CLOEXEC)) >= 0;
			for (k = 0; ok && k < 3; k++)
				ok = gpu_rom_rec_read(gfd, master[k], &nid[0],
				    &rec) == 0 && gpu_rom_judge(0, &rec, &seen,
				    NULL) == GPU_ROM_APPROVED &&
				    rec.how == GPU_ROM_HOW_INSTALL &&
				    gpu_rom_rec_read(gfd, master[k], &nid[1],
				    &rec) == 1;
			if (gfd >= 0)
				(void)close(gfd);
		}
		if (ok)
			PASS();
		else
			FAILM("a world's NIC record missing, not approved, or "
			    "one of a ROM");

		/*
		 * Each world's kernel store: named by its master
		 * (KEYS_BLOB_KERNELS), keyed by keys_data_key of that name,
		 * thin, the install's one time, and the release's kernels
		 * laid whole in it: the index byte for byte, its two blobs,
		 * no .new.
		 */
		TEST("each world's kernel store: its name and key, the kernels");
		{
			char	nm[KEYS_BLOB_NAME_LEN + 1], st[300], ix[600];
			uint8_t	*want;
			size_t	 wlen;

			(void)snprintf(st, sizeof(st), "%s/images", smnt);
			(void)snprintf(ix, sizeof(ix), "%s/rel/%s/index", dir,
			    APPLIANCE_KERNELS_NAME);
			want = slurp(ix, &wlen);
			for (k = 0, ok = swm_up && named && want != NULL;
			    ok && k < 3; k++) {
				ok = keys_blob_name(master[k],
				    KEYS_BLOB_KERNELS, NULL, nm) == 0 &&
				    snprintf(img, sizeof(img), "%s/%s", st,
				    nm) > 0 && stat(img, &sb) == 0 &&
				    (uint64_t)sb.st_size == bytes &&
				    sb.st_mtim.tv_sec == esp_t.tv_sec &&
				    sb.st_mtim.tv_nsec == esp_t.tv_nsec &&
				    kernels_laid(st, master[k], want, wlen);
			}
			free(want);
		}
		if (ok)
			PASS();
		else
			FAILM("a store missing, misnamed, keyed wrong, or "
			    "not laid");

		TEST("each home: its world's key, the session's, 0700, skel");
		ok = swm_up && named;
		for (k = 0; ok && k < 2; k++) {
			DIR		*d;
			struct dirent	*de;

			(void)snprintf(img, sizeof(img), "%s/images/%s", smnt,
			    homes[k]);
			if (dom0_mount(img, k == 0 ? hkey : rkey, "home", &dci,
			    home, sizeof(home)) != 0) {
				printf("\n    %s does not open with its key",
				    img);
				ok = 0;
				break;
			}
			ok = stat(home, &sb) == 0 &&
			    sb.st_uid == APPLIANCE_SESSION_UID &&
			    (sb.st_mode & 07777) == 0700;
			/* Every entry of the installer's /etc/skel, uid's. */
			if (ok && (d = opendir("/etc/skel")) != NULL) {
				while (ok && (de = readdir(d)) != NULL) {
					if (strcmp(de->d_name, ".") == 0 ||
					    strcmp(de->d_name, "..") == 0)
						continue;
					(void)snprintf(p, sizeof(p), "%s/%s",
					    home, de->d_name);
					ok = lstat(p, &sb) == 0 &&
					    sb.st_uid == APPLIANCE_SESSION_UID;
					if (!ok)
						printf("\n    %s: missing, or "
						    "not session's", p);
				}
				(void)closedir(d);
			}
			/* Its .bashrc sets no prompt: the root's shows. */
			(void)snprintf(p, sizeof(p), "%s/.bashrc", home);
			got = ok ? slurp(p, &glen) : NULL;
			ok = ok && got != NULL &&
			    strstr((char *)got, "PS1") == NULL &&
			    lstat(p, &sb) == 0 &&
			    sb.st_uid == APPLIANCE_SESSION_UID;
			free(got);
			dom0_umount(home, &dci);
		}
		/* The two homes are two keys: the A/B one is not rescue's. */
		ok = ok && memcmp(hkey, rkey, sizeof(hkey)) != 0;
		/*
		 * The homes were opened as a world opens them, and their times
		 * moved: the store's one time given back, as the monitor does
		 * after a world's use (session_store_stamp).
		 */
		planted = swm_up && plant_log(smnt) == 0 &&
		    stamp_store(smnt) == 0;
		if (swm_up)
			dom0_umount(smnt, &dcs);
		if (ok && no_mappers())
			PASS();
		else
			FAILM("a home is wrong, or a mapping stayed");

		/*
		 * swmtool update-boot on the install's own vfat ESP: mounted
		 * in a namespace of its own (at SWM_EFI, the hook, as the ESP
		 * is on a loop device), updated, unmounted; then the ESP
		 * opened read-only holds the new pair -- A the release, B A's
		 * old image, each paired, keys.wrap and the stub as they were,
		 * one time on every entry -- and no one holds it.
		 */
		{
			static const char	 pwl[] = "marco banana12\n"
			    "marcob cherry12\n";
			struct up_state		 uw, ui;
			struct timespec		 ut;
			struct statx_timestamp	 rb0[UP_FILES], rb1[UP_FILES];
			size_t			 nr0, nr1;
			char			 efi[600], pwu[600], rel8[600];
			char			 espdev[80], *uv[8], *dv[10];
			char			 relo[600];
			char			 found[LABEL_DEV_MAX];
			int			 fd, rc;

			release_of("rel8", 0, REL_VERSION + 1, REL_DATE, "");
			at("pwu", pwu, sizeof(pwu));
			put(pwu, pwl, sizeof(pwl) - 1, 0600);
			at("efi", efi, sizeof(efi));
			(void)mkdir(efi, 0700);
			at("rel8/" APPLIANCE_IMAGE, rel8, sizeof(rel8));
			(void)snprintf(espdev, sizeof(espdev), "%sp1", dev);

			/*
			 * The ESP by its label, as swmtool update-boot finds
			 * it with no --esp: mkfs.vfat's own FAT32 boot sector
			 * read.  This host may have an ESP of its own: then
			 * none is taken, and each is named, this one too.
			 */
			TEST("the install's ESP found by its FAT32 label");
			rc = caught(esp_by_label, found, buf, sizeof(buf));
			(void)snprintf(q, sizeof(q), "labelled '%s': %s\n",
			    INSTALL_LABEL_ESP, espdev);
			if ((rc == 0 && strcmp(found, espdev) == 0) ||
			    (rc == -2 && strstr(buf, q) != NULL))
				PASS();
			else
				FAILM(buf);

			uv[0] = swmtool;
			uv[1] = w_upgrade;
			uv[2] = w_esp;
			uv[3] = espdev;
			uv[4] = w_passwords;
			uv[5] = pwu;
			uv[6] = rel8;
			uv[7] = NULL;
			/*
			 * The credentials first: a second line with no
			 * password, or a file of three, or none and no
			 * terminal, refused before the ESP is mounted.
			 */
			TEST("swmtool update-boot: "
			    "A's and B's lines, or a tty");
			puts_to(pwu, "marco banana12\nmarcob\n", 0600);
			ok = run_log("lu0", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("lu0", "--passwords: line 2");
			puts_to(pwu, "marco banana12\nmarcob cherry12\n"
			    "rescue rescue12\n", 0600);
			ok = ok && run_log("lu1", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("lu1", "more than two lines");
			/* Its stdin no terminal, whatever this test's is. */
			uv[4] = rel8;
			uv[5] = NULL;
			if ((fd = dup(STDIN_FILENO)) < 0 ||
			    (rc = open("/dev/null", O_RDONLY)) < 0 ||
			    dup2(rc, STDIN_FILENO) < 0 || close(rc) != 0)
				err(1, "stdin");
			ok = ok && run_log("lu3", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("lu3", "no terminal to ask on");
			if (dup2(fd, STDIN_FILENO) < 0 || close(fd) != 0)
				err(1, "stdin back");
			uv[4] = w_passwords;
			uv[5] = pwu;
			put(pwu, pwl, sizeof(pwl) - 1, 0600);
			if (ok)
				PASS();
			else
				FAILM("taken");

			/*
			 * The install wrote every ESP file again, in name
			 * order, after the stub: vfat's creation times say
			 * nothing of which world's blobs were made when.
			 */
			TEST("the install's ESP: each file born in name order");
			nr0 = nr1 = 0;
			ok = mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0 &&
			    btimes(mnt, rb0, UP_FILES, &nr0) == 0 &&
			    bt_in_order(rb0, nr0);
			(void)umount(mnt);
			if (ok)
				PASS();
			else
				FAILM("no creation time, or out of order");

			TEST("swmtool update-boot on "
			    "the install's ESP: A new, B "
			    "A's old");
			ok = mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0;
			ok = ok && up_state_of("esp", &uw) == 0;
			nr0 = 0;
			ok = ok && btimes(mnt, rb0, UP_FILES, &nr0) == 0;
			(void)umount(mnt);
			(void)setenv("SWM_EFI", efi, 1);
			rc = run_log("lu", NULL, NULL, uv);
			(void)unsetenv("SWM_EFI");
			ok = ok && rc == 0 && logged("lu", "SWM_EFI: test "
			    "hook") &&
			    logged("lu", "Writing the boot files... ") &&
			    !mounted_under(dir);
			/* Unmounted: the device is no one's. */
			fd = open(espdev, O_RDONLY | O_EXCL | O_CLOEXEC);
			ok = ok && fd >= 0;
			if (fd >= 0)
				(void)close(fd);
			memset(&ut, 0, sizeof(ut));
			stub = got = NULL;
			/*
			 * The loader is rel8's stub now, the one its
			 * swmstub.signed carries, not the
			 * install's.
			 */
			at("rel8/stub", p, sizeof(p));
			(void)snprintf(img, sizeof(img),
			    "%s/EFI/BOOT/BOOTX64.EFI", mnt);
			ok = ok && mount(espdev, mnt, "vfat", MS_RDONLY,
			    NULL) == 0 && up_state_of("esp", &ui) == 0 &&
			    up_done(&uw, &ui, "rel8") && !has_new("esp") &&
			    one_mtime(mnt, &ut, 0) && ut.tv_sec != 0 &&
			    (stub = slurp(p, &slen)) != NULL &&
			    (got = slurp(img, &glen)) != NULL && slen == glen &&
			    memcmp(stub, got, slen) == 0;
			/* Every file born again, the stub and keys.wrap too. */
			ok = ok && btimes(mnt, rb1, UP_FILES, &nr1) == 0 &&
			    reborn(rb0, nr0, rb1, nr1);
			free(stub);
			free(got);
			(void)umount(mnt);
			explicit_bzero(&uw, sizeof(uw));
			explicit_bzero(&ui, sizeof(ui));
			if (ok)
				PASS();
			else {
				show_log("lu");
				FAILM("not updated, or not unmounted");
			}

			/*
			 * The release it ran before, rel, older now than A's
			 * (rel8): refused, the ESP as it was; with --force
			 * taken, A rel again and B rel8.
			 */
			TEST("swmtool update-boot: "
			    "an older release, then "
			    "--force");
			at("rel/" APPLIANCE_IMAGE, relo, sizeof(relo));
			uv[6] = relo;
			dv[0] = swmtool;
			dv[1] = w_upgrade;
			dv[2] = w_force;
			for (k = 2; uv[k] != NULL; k++)
				dv[k + 1] = uv[k];
			dv[k + 1] = NULL;
			memset(&uw, 0, sizeof(uw));
			memset(&ui, 0, sizeof(ui));
			ok = mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0 &&
			    up_state_of("esp", &uw) == 0;
			(void)umount(mnt);
			(void)setenv("SWM_EFI", efi, 1);
			ok = ok && run_log("lud", NULL, NULL, uv) ==
			    INSTALL_EXIT_UNWRITTEN &&
			    logged("lud", "older than the boot's ") &&
			    mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0;
			ok = ok && up_state_of("esp", &ui) == 0 &&
			    memcmp(&uw, &ui, sizeof(uw)) == 0;
			(void)umount(mnt);
			ok = ok && run_log("lud2", NULL, NULL, dv) == 0 &&
			    logged("lud2", "Writing the boot files... ") &&
			    mount(espdev, mnt, "vfat", MS_RDONLY, NULL) == 0;
			(void)unsetenv("SWM_EFI");
			ok = ok && up_state_of("esp", &uw) == 0 &&
			    up_done(&ui, &uw, "rel") && !has_new("esp");
			(void)umount(mnt);
			uv[6] = rel8;
			explicit_bzero(&uw, sizeof(uw));
			explicit_bzero(&ui, sizeof(ui));
			if (ok)
				PASS();
			else
				FAILM("taken unasked, or not taken asked");

			passwd_on_install(espdev, efi, mnt);
			if (named)
				add_on_install(espdev, efi, dev, disk,
				    master[0], roots, homes[0], master);

			/* The hook, off a loop device: not honoured. */
			TEST("swmtool update-boot off a loop device: no hook");
			uv[3] = (char *)"/dev/null";
			(void)setenv("SWM_EFI", efi, 1);
			rc = run_log("lu2", NULL, NULL, uv);
			(void)unsetenv("SWM_EFI");
			if (rc == 1 && !logged_quiet("lu2", "test hook") &&
			    logged("lu2", "mount /dev/null at /efi"))
				PASS();
			else
				FAILM("the hook was honoured");
		}

		/*
		 * Every world holds the disk key and can plant a link in
		 * swmdata's log; read-boot-log, run as root, copies regular
		 * files only (it mounts nosymfollow and skips the rest).
		 */
		TEST("read-boot-log copies a log's files, no link, no directory");
		ok = planted && read_log_only_files(dev) && no_mappers();
		loop_free(dev);
		if (ok)
			PASS();
		else
			FAILM("it failed, or copied a link or a directory");
		explicit_bzero(master, sizeof(master));
		explicit_bzero(disk, sizeof(disk));
		explicit_bzero(key, sizeof(key));
		explicit_bzero(hkey, sizeof(hkey));
		explicit_bzero(rkey, sizeof(rkey));

		share_legs();
		rekey_legs(b);
		byol_header_legs();
		share_wizard_legs();
		session_legs();

		/*
		 * The old install's partition 1 -- its keys.wrap and sealed
		 * disk key -- is shredded where the new layout does not
		 * cover it.  The control: the same new layout over an old
		 * partition 1 that ends short of the mark leaves the mark.
		 */
		TEST("an old partition 1 is shredded past the new ESP");
		ok = old_install("d3.img", 512, 1500, (off_t)OLD_MARK, "l6",
		    &kept3) == 0 &&
		    old_install("d4.img", 512, 300, (off_t)OLD_MARK, "l7",
		    &kept4) == 0;
		if (!ok)
			FAILM("an install did not run as it should");
		else if (kept3)
			FAILM("the mark in the old partition 1 stayed");
		else if (!kept4)
			FAILM("the control's mark went: the leg proves nothing");
		else
			PASS();

		/*
		 * The new ESP is zeroed whole before it is made vfat: what a
		 * disk with no table held there (an old install whose table
		 * was lost) is gone, and mkfs.vfat alone would have left it.
		 */
		TEST("the new ESP is zeroed whole before it is made");
		if (old_install("d5.img", 512, 0, (off_t)ESP_MARK, "l8",
		    &kept5) != 0)
			FAILM("the install did not run as it should");
		else if (kept5)
			FAILM("the mark inside the new ESP stayed");
		else
			PASS();

		/*
		 * A 4Kn disk (logical sectors of 4096): the GPT script gives
		 * sfdisk its own sectors, so the partitions lie where the
		 * layout says -- the install gets past their proof, and
		 * zeroes the ESP, to the fill.
		 */
		TEST("a 4Kn disk: the partitions lie where they are proved");
		if (old_install("d6.img", 4096, 0, (off_t)ESP_MARK, "l9",
		    &kept6) != 0)
			FAILM("the install did not reach the fill");
		else if (kept6)
			FAILM("the mark inside the new ESP stayed");
		else
			PASS();

		/*
		 * appliance_parts on a disk whose table is not the layout's
		 * (an old ESP of 300 MiB where the layout puts 1024): refused,
		 * by name of the reason, and nothing written -- the ESP is
		 * not zeroed, the mark in the old partition 1 stays.
		 */
		TEST("a table not the layout's: refused before any write");
		ok = loop_disk("d7.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			uint8_t	mk[4096], bk[4096];
			char	cmd[512];
			int	fd;

			memset(mk, 0x5a, sizeof(mk));
			(void)snprintf(cmd, sizeof(cmd), "printf 'label: "
			    "gpt\\nstart=1MiB, size=300MiB, type=uefi\\n' | "
			    "sfdisk -q '%s' >/dev/null 2>&1 && udevadm settle",
			    dev);
			ok = system(cmd) == 0 &&
			    (fd = open(dev, O_RDWR | O_CLOEXEC)) >= 0;
			if (ok) {
				ok = pwrite(fd, mk, sizeof(mk),
				    (off_t)(100 * MIB)) ==
				    (ssize_t)sizeof(mk) && fsync(fd) == 0;
				(void)close(fd);
			}
			answer_at("pp.conf", "us", dev, "UTC", REPO,
			    "allow_hotplug = yes\nswap = none\n");
			b->answer = "pp.conf";
			b->disk = dev;
			b->disk_bytes = DISK_BYTES;
			ok = ok && caught(build, b, buf, sizeof(buf)) == 0 &&
			    (b->app.diskfd = open(dev, O_RDONLY |
			    O_CLOEXEC)) >= 0;
			ok = ok && caught(appliance_parts, &b->app, buf,
			    sizeof(buf)) != 0 &&
			    strstr(buf, "not ones laid out") != NULL;
			if (b->app.diskfd >= 0)
				(void)close(b->app.diskfd);
			unbuild(b);
			b->answer = "a.conf";
			b->disk = FAKE_DISK;
			b->disk_bytes = 64 * GIB;
			if (ok && (fd = open(dev, O_RDONLY | O_CLOEXEC)) >= 0) {
				ok = pread(fd, bk, sizeof(bk),
				    (off_t)(100 * MIB)) ==
				    (ssize_t)sizeof(bk) &&
				    memcmp(mk, bk, sizeof(mk)) == 0;
				(void)close(fd);
			}
			loop_free(dev);
		}
		if (ok)
			PASS();
		else
			FAILM(buf);

		/*
		 * The install killed while its fill runs, from a stand-in
		 * host with shared propagation (standin_host): the lay-down's
		 * namespace, private all the way down, keeps the ESP, swmdata
		 * and the image from its parent.  What it mapped is then
		 * closed and its ESP freed: cleanup, not a proof.
		 */
		TEST("killed halfway: the installer's mounts never reach its "
		    "parent");
		ok = loop_disk("d8.img", 512, dev, sizeof(dev)) == 0;
		if (ok) {
			prov_mnt	 pts[MNT_MAX];
			char		 a[512], pass[512], *av[8];
			char		*line = NULL;
			size_t		 cap = 0;
			FILE		*f;
			pid_t		 host, pid = -1;
			int		 fds[2], st, npts = 0, left = 0;

			answer_at("hk.conf", "us", dev, "UTC", REPO,
			    "allow_hotplug = yes\nswap = none\n");
			at("hk.conf", a, sizeof(a));
			at("pw", pass, sizeof(pass));
			at("hold.ready", q, sizeof(q));
			(void)snprintf(p, sizeof(p), "%sp1", dev);
			av[0] = swmtool;
			av[1] = w_install;
			av[2] = w_batch;
			av[3] = w_passwords;
			av[4] = pass;
			av[5] = a;
			av[6] = NULL;
			(void)fflush(stdout);
			if (pipe2(fds, O_CLOEXEC) != 0)
				err(1, "pipe2");
			if ((host = fork()) == -1)
				err(1, "fork");
			if (host == 0) {
				(void)close(fds[0]);
				st = standin_host(av, "l10", p, q, fds[1]);
				(void)fflush(stdout);
				_exit(st == 0 ? 0 : 1);
			}
			(void)close(fds[1]);
			if ((f = fdopen(fds[0], "r")) == NULL)
				err(1, "fdopen");
			if (getline(&line, &cap, f) > 0)
				pid = (pid_t)strtol(line, NULL, 10);
			while (getline(&line, &cap, f) > 0) {
				line[strcspn(line, "\n")] = '\0';
				if (npts < MNT_MAX && is_prov_mnt(line))
					(void)snprintf(pts[npts++],
					    sizeof(pts[0]), "%s", line);
			}
			free(line);
			(void)fclose(f);
			ok = waitpid(host, &st, 0) == host && WIFEXITED(st) &&
			    WEXITSTATUS(st) == 0;
			if (pid > 0)
				left = killed_left(pid, p, pts, npts);
			ok = ok && left && npts > 0;
			loop_free(dev);
		}
		if (ok)
			PASS();
		else
			FAILM("its mounts reached its parent, or stayed");

		TEST("no log holds a password");
		ok = 1;
		{
			static const char *const	logs[] = { "l0", "l1",
			    "l2", "l3", "l3h", "l4", "l4n", "l5", "t5", "l6",
			    "l7", "l8", "l9", "l10", "lu", "lu0", "lu1", "lu2",
			    "lu3", "lsh" };

			for (k = 0; k < (int)(sizeof(logs) /
			    sizeof(logs[0])); k++)
				if (!log_secret_free(logs[k]))
					ok = 0;
		}
		if (ok)
			PASS();
		else
			FAILM("a password reached a log");

		/*
		 * Nothing this run made is left: every mapping (a swap fill's
		 * too) and loop device (cryptsetup's on an image as well) is
		 * gone, counted against the start -- closed --deferred, a
		 * moment is allowed -- and nothing is mounted.
		 */
		TEST("nothing is left: no mapping, mount or loop device");
		for (k = 0; k < 50 && (count_loops() != base_loops ||
		    count_maps() != base_maps); k++)
			(void)usleep(100000);
		if (no_mappers() && !mounted_under(dir) && !loops_on(dir) &&
		    count_loops() == base_loops && count_maps() == base_maps)
			PASS();
		else
			FAILM("something stayed");
	}
}

/*
 * The legs, in the order a whole run takes them: here a leg is an area of
 * the installer, its name one or more of these functions.  Each runs from
 * the fixtures main lays and its own, so a leg runs alone (TA_LEGS) as it
 * runs in the whole.
 */
static const struct leg {
	const char	*name;
	void		(*run)(struct built *);
} legs[] = {
	{ "release",	release_dir },
	{ "nicrom",	nic_rom },
	{ "release",	release_refused },
	{ "plan",	lay_down },
	{ "layout",	layout },
	{ "byol",	byol_update },
	{ "answer",	answers },
	{ "fill",	root_files },
	{ "byol",	byol_fill },
	{ "byol",	byol_uplink },
	{ "byol",	byol_vm_update },
	{ "update",	update_boot },
	{ "passwd",	passwd_legs },
	{ "cli",	swmtool_cli },
	{ "byol",	byol_laid },
	{ "install",	install_loop },
};
#define NLEGS	(sizeof(legs) / sizeof(legs[0]))

/* Is name a word of the space list? */
static int
leg_named(const char *list, const char *name)
{
	size_t	n = strlen(name);

	for (; *list != '\0'; list += strcspn(list, " "),
	    list += *list == ' ')
		if (strncmp(list, name, n) == 0 &&
		    (list[n] == ' ' || list[n] == '\0'))
			return (1);
	return (0);
}

/*
 * The legs this build runs: a release build (test_appliance_release) is
 * here for the slot configs a release lays down, and for no leg past
 * them.
 */
static size_t
legs_here(void)
{
#ifdef APPLIANCE_RELEASE_PK_IS_TEST
	return (NLEGS);
#else
	size_t	i;

	for (i = 0; legs[i].run != lay_down; i++)
		;
	return (i + 1);
#endif
}

/*
 * The legs a run takes: TA_LEGS, a comma list of their names, or every
 * leg this build runs when it is unset or empty.  The names are
 * TA_LEG_NAMES, regress/Makefile's TA_LEGS_ALL, in legs[]'s order: a leg
 * in one and not the other fails every run.  A name no leg here has is a
 * usage error, not a run of nothing.
 */
static void
legs_pick(int on[NLEGS], size_t here)
{
	const char	*w = getenv("TA_LEGS"), *s;
	char		 names[200] = "";
	size_t		 i, n;
	int		 hit;

	for (i = 0; i < NLEGS; i++)
		if (!leg_named(names, legs[i].name)) {
			if (*names != '\0')
				(void)strlcat(names, " ", sizeof(names));
			(void)strlcat(names, legs[i].name, sizeof(names));
		}
	if (strcmp(names, TA_LEG_NAMES) != 0)
		errx(2, "legs[] (%s) are not TA_LEG_NAMES (%s)", names,
		    TA_LEG_NAMES);
	for (i = 0; i < NLEGS; i++)
		on[i] = i < here && (w == NULL || *w == '\0');
	for (s = w; s != NULL && *s != '\0'; s += n + (s[n] == ',')) {
		n = strcspn(s, ",");
		for (i = 0, hit = 0; i < here; i++)
			if (strlen(legs[i].name) == n &&
			    strncmp(s, legs[i].name, n) == 0)
				on[i] = hit = 1;
		if (!hit)
			errx(2, "TA_LEGS: no leg %.*s in this build", (int)n,
			    s);
	}
}

int
main(int argc, char **argv)
{
	struct built	 b;
	char		 p[600];
	size_t		 i, here;
	int		 on[NLEGS];

	tally_unplanned();
	if (argc == 3 && strcmp(argv[1], "--labels") == 0)
		return (labels_of(argv[2]));
	here = legs_here();
	legs_pick(on, here);
#ifdef APPLIANCE_RELEASE_PK_IS_TEST
	printf("appliance (a dom0 with worlds, laid down):\n");
#else
	printf("appliance, a release build (its slot configs):\n");
#endif
	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	(void)chmod(dir, 0755);
	(void)snprintf(unode, sizeof(unode), "/dev/.swo-swmdata-%ld",
	    (long)getpid());
	if (setenv("TMPDIR", dir, 1) != 0 ||
	    setenv("SWM_UNLOCK_NODE", unode, 1) != 0)
		err(1, "setenv");
	fw_fixture();
	if (atexit(cleanup) != 0)
		err(1, "atexit");
	/* A run that hangs is a failure, not a wait. */
	(void)signal(SIGALRM, watchdog);
	(void)alarm(WATCHDOG_S);
	{
		ssize_t	l = readlink("/proc/self/exe", bindir,
		    sizeof(bindir) - 1);

		if (l < 0)
			err(1, "readlink");
		bindir[l] = '\0';
		*strrchr(bindir, '/') = '\0';
	}
	release_at("rel", 0);
	answer_at("a.conf", "us", FAKE_DISK, "UTC", REPO, NULL);
	b.disk = FAKE_DISK;
	b.disk_bytes = 64 * GIB;
	b.ram_bytes = 4 * GIB;
	b.answer = "a.conf";
	b.release = "rel";

	for (i = 0; i < here; i++)
		if (on[i])
			legs[i].run(&b);

	(void)snprintf(p, sizeof(p), "rm -rf --one-file-system '%s'", dir);
	(void)system(p);
	(void)argv;
	return (tally_done());
}
