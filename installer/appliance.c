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
 * The appliance, a dom0 with worlds: the answer's worlds made into
 * provision's input.  Each world is a session of the world's name; each
 * of its slots (A and B, or the one) boots the one signed image the media
 * carry, with a world config of its own (dom0.conf, fstab, hostname).  A
 * world has one root, named anew at random (label_new), its slots share:
 * A and B switch the boot image, never the root.  A container world has a
 * home, named the same way, its slots share; a VM world's home is inside
 * its image; so is a VM session's, one image its slots share.  An A/B world a
 * session of which is in its share (world_share, world_session_share: each
 * asked, none by default) has one more image, its share, mounted by its dom0
 * at SESSION_SHARE_ROOT for those sessions alone.  The configs are the ones
 * the stick proved, less its test probes.  Nothing here touches a disk.
 */

#include "installer/appliance.h"
#include "lib/libdigest/sha256.h"
#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"	/* TPM2_SEALED_MAX: the TOTP seal */
#include "lib/libsession/gpu.h"	/* gpu_scan, gpu_is_net */
#include "lib/libsession/session.h"	/* SESSION_IMAGE_ROOT, _AGENT_PATH */
#include "lib/libsession/sysfs.h"	/* sys_line */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>

#include <linux/fs.h>	/* BLKGETSIZE64 */
#include <linux/magic.h>	/* SYSFS_MAGIC */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Each session's color (session_color: its window borders), by its slot's
 * place in its world, A's or B's, and its own, the world's then each VM's:
 * by its place on the disk, a booted decoy's would say how many slots come
 * before it.  The bar keeps the compositor's default: a dark tint under its
 * text was unreadable.
 */
static const char *const	session_colors[][1 + INSTALL_SESSIONS_MAX] = {
	{ "rgb:2e/8b/c0", "rgb:2e/9e/6b", "rgb:8e/5b/b5", "rgb:c0/8a/2e",
	    "rgb:2e/b3/b3" },
	{ "rgb:8b/2e/2e", "rgb:6b/8e/23", "rgb:b5/47/8e", "rgb:c0/5a/2e",
	    "rgb:5a/6f/b5" },
};

/*
 * The key the boot image must be signed with: built in, as the stub's is
 * (lib/libkeys/release.mk, RELEASE_KEY), never read from beside the image
 * it checks.  With none built in, no appliance is laid down; the TEST key
 * says so at compile time and on every install.
 */
#ifdef APPLIANCE_RELEASE_PK
/* A short initializer would zero-pad the key without a word. */
_Static_assert(sizeof((const uint8_t[])APPLIANCE_RELEASE_PK) ==
    KEYS_SIGN_PK_LEN, "APPLIANCE_RELEASE_PK is not KEYS_SIGN_PK_LEN bytes");
static const uint8_t	release_key[KEYS_SIGN_PK_LEN] = APPLIANCE_RELEASE_PK;
static const uint8_t	*const release_pk = release_key;
#else
static const uint8_t	*const release_pk = NULL;
#endif
#ifdef APPLIANCE_RELEASE_PK_IS_TEST
#pragma message "swmtool: built with the TEST release key -- dev/regress ONLY, never ship"
static const int	release_test = 1;
#else
static const int	release_test = 0;
#endif
#ifdef APPLIANCE_RELEASE_PK_NOT_RELEASE
#pragma message "swmtool: built with a key that is not a release's (not-a-release)"
static const int	release_notrel = 1;
#else
static const int	release_notrel = 0;
#endif
/* The installer key: what an installer kernel is signed with. */
#ifdef APPLIANCE_INSTALLER_PK
_Static_assert(sizeof((const uint8_t[])APPLIANCE_INSTALLER_PK) ==
    KEYS_SIGN_PK_LEN, "APPLIANCE_INSTALLER_PK is not KEYS_SIGN_PK_LEN bytes");
static const uint8_t	installer_key[KEYS_SIGN_PK_LEN] =
    APPLIANCE_INSTALLER_PK;
static const uint8_t	*const installer_pk = installer_key;
#else
static const uint8_t	*const installer_pk = NULL;
#endif
/*
 * The kernel key: what the release's VM kernel index is signed with, the
 * body of a signify public key (pkalg, keynum, key), built in from
 * RELEASE_KEY's kernel key (lib/libkeys/release.mk), the one the launcher
 * pins.
 */
#define APPLIANCE_KERNEL_PK_LEN	(10 + KEYS_SIGN_PK_LEN)
#ifdef APPLIANCE_KERNEL_PK
_Static_assert(sizeof((const uint8_t[])APPLIANCE_KERNEL_PK) ==
    APPLIANCE_KERNEL_PK_LEN,
    "APPLIANCE_KERNEL_PK is not a signify key's body");
static const uint8_t	kernel_key[APPLIANCE_KERNEL_PK_LEN] =
    APPLIANCE_KERNEL_PK;
static const uint8_t	*const kernel_pk = kernel_key;
#else
static const uint8_t	*const kernel_pk = NULL;
#endif

/* <dir>/<name>, or NULL. */
static char *
media_path(const char *dir, const char *name)
{
	char	*p;

	if (asprintf(&p, "%s/%s", dir, name) < 0) {
		warn("asprintf");
		return (NULL);
	}
	return (p);
}

char *
appliance_keymap_path(const char *dir, const char *layout)
{
	struct stat	 sb;
	char		*path;

	if (!answer_valid("keyboard", layout) || asprintf(&path,
	    "%s/" APPLIANCE_KEYMAPS "/%s.xkb", dir, layout) < 0)
		return (NULL);
	if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    sb.st_size == 0 || (uint64_t)sb.st_size > KEYS_KEYMAP_MAX) {
		free(path);
		return (NULL);
	}
	return (path);
}

const uint8_t *
appliance_release_key(int *test)
{
	if (release_pk == NULL)
		warnx("this swmtool was built with no release key "
		    "(RELEASE_KEY): it lays no appliance down, and updates "
		    "none");
	*test = release_test;
	return (release_pk);
}

const uint8_t *
appliance_installer_key(void)
{
	if (installer_pk == NULL)
		warnx("this swmtool was built with no installer key "
		    "(RELEASE_KEY)");
	return (installer_pk);
}

int
appliance_not_release(void)
{
	return (release_notrel);
}

const uint8_t *
appliance_kernel_key(size_t *len)
{
	if (kernel_pk == NULL)
		warnx("this swmtool was built with no kernel key (KERNEL_PUB): "
		    "it lays no kernels");
	*len = APPLIANCE_KERNEL_PK_LEN;
	return (kernel_pk);
}

/* Is dir a local xbps repo, its x86_64 index a regular file?  0, or -1. */
int
repo_is(const char *dir)
{
	struct stat	sb;
	char		p[PATH_MAX];

	if ((size_t)snprintf(p, sizeof(p), "%s/x86_64-repodata", dir) >=
	    sizeof(p) || lstat(p, &sb) != 0 || !S_ISREG(sb.st_mode))
		return (-1);
	return (0);
}

/* Is dir a release's VM kernels, its index a regular file?  0, or -1. */
int
kernels_is(const char *dir)
{
	struct stat	sb;
	char		p[PATH_MAX];

	if ((size_t)snprintf(p, sizeof(p), "%s/index", dir) >= sizeof(p) ||
	    lstat(p, &sb) != 0 || !S_ISREG(sb.st_mode))
		return (-1);
	return (0);
}

int
appliance_media(const char *dir, struct appliance_media *m)
{
	struct stat	 sb;
	char		*impath = NULL;
	int		 rc = -1, test;

	memset(m, 0, sizeof(*m));
	if (appliance_release_key(&test) == NULL)
		return (-1);
	if (!test && release_notrel)
		warnx("release key that is not release's (not-a-release: "
		    "the nightly's): for testing, not for a real machine");
	if ((m->stub = media_path(dir, APPLIANCE_STUB)) == NULL ||
	    (m->repo = media_path(dir, APPLIANCE_REPO_NAME)) == NULL ||
	    (m->kernels = media_path(dir, APPLIANCE_KERNELS_NAME)) == NULL ||
	    (impath = media_path(dir, APPLIANCE_IMAGE)) == NULL)
		goto out;
	if (lstat(m->stub, &sb) != 0 || !S_ISREG(sb.st_mode) ||
	    sb.st_size == 0 || (unsigned long long)sb.st_size >
	    KEYS_BOOT_BLOB_MAX) {
		warnx("%s: stub is not there (file of 1 to %lu bytes)",
		    m->stub, KEYS_BOOT_BLOB_MAX);
		goto out;
	}
	m->stubsize = (size_t)sb.st_size;
	if (repo_is(m->repo) != 0) {
		warnx("%s: worlds' repo is not there (make release)",
		    m->repo);
		goto out;
	}
	if (kernels_is(m->kernels) != 0) {
		warnx("%s: VM kernels are not there (make release)",
		    m->kernels);
		goto out;
	}
	/* The image, signed: the stub's blob cap bounds what is read. */
	if ((m->image = provision_read(AT_FDCWD, impath, impath,
	    KEYS_IMAGE_PREFIX_LEN + 1, KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD,
	    &m->imagelen)) == NULL)
		goto out;
	if ((m->keymaps = strdup(dir)) == NULL) {
		warn("strdup");
		goto out;
	}
	rc = 0;
out:
	free(impath);
	if (rc != 0) {
		free(m->stub);
		free(m->repo);
		free(m->kernels);
		free(m->image);
		memset(m, 0, sizeof(*m));
	}
	return (rc);
}

/* Slot's color c (appliance.h). */
const char *
appliance_color(int slot, int c)
{
	return (session_colors[slot][c]);
}

/*
 * A VM's daemon: the dom0's, or byol's in its tree (not a link: the
 * launcher's exec gate refuses one).
 */
#define APPLIANCE_VMM		"/usr/local/bin/swm-vmm"
#define BYOL_VMM		"/" INSTALL_BYOL_TREE "/build/vmm/swm-vmm"

/*
 * Session s's lines, u its place in its world: its uid past the world's
 * (the monitor refuses two on one), slot's color c.  root is an image's
 * label in the store, the appliance's, or byol's path: a container's
 * directory or a VM's disk.  A VM boots the signed guest-std blob, found
 * and verified by the launcher.
 */
/* s's isolation and its root: a label in the store, or byol's path. */
static void
root_lines(FILE *f, const char *s, const char *iso, const char *root)
{
	fprintf(f, "session_isolation[%s]\t= %s\n", s, iso);
	if (root[0] != '/')
		fprintf(f, "session_image[%s]\t= " SESSION_IMAGE_ROOT "/%s\n",
		    s, root);
	else
		fprintf(f, "session_%s[%s]\t= %s\n", strcmp(iso, "vm") == 0 ?
		    "disk" : "rootfs", s, root);
}

/* A VM's daemon: the release's VMM, or, on byol (root a path), its tree's. */
static void
vmm_line(FILE *f, const char *s, const char *root)
{
	fprintf(f, "session_daemon[%s]\t= %s\n", s, root[0] == '/' ?
	    BYOL_VMM : APPLIANCE_VMM);
}

void
appliance_session_lines(FILE *f, const char *s, const char *iso,
    const char *root, int slot, const char *net, int u, int c, int share,
    const char *gpu)
{
	root_lines(f, s, iso, root);
	fprintf(f,
	    "session_uid[%s]\t= %d\n"
	    "session_color[%s]\t= %s\n",
	    s, APPLIANCE_SESSION_UID + u, s, session_colors[slot][c]);
	if (net != NULL)
		fprintf(f, "session_net[%s]\t= %s\n", s, net);
	if (strcmp(iso, "vm") == 0)
		vmm_line(f, s, root);
	if (share)
		appliance_share_lines(f, s);
	if (gpu != NULL && strcmp(gpu, "none") != 0)
		fprintf(f, "session_gpu[%s]\t= %s\n", s, gpu);
}

void
appliance_shape_lines(FILE *f, const struct install_shape_def *d,
    const struct install_shape *sh, const char *root, int net)
{
	fprintf(f, "session_class[%s]\t= disposable\n", d->name);
	root_lines(f, d->name, "vm", root);
	fprintf(f, "session_net[%s]\t= %s\n", d->name, net ? d->net : "none");
	vmm_line(f, d->name, root);
	if (d->gpu != NULL)
		fprintf(f, "session_gpu[%s]\t= %s\n", d->name, d->gpu);
	fprintf(f, "program[%s]\t= %s\n"
	    "session_program[%s]\t= %s\n", d->name, sh->program, d->name,
	    d->name);
}

void
appliance_disposable_lines(FILE *f, const char *s, const char *disposables)
{
	const struct install_shape_def	*d;
	size_t				 i;

	for (i = 0; disposables != NULL && (d = answer_shape_def(i)) != NULL;
	    i++)
		if (answer_has_set(disposables, d->name))
			fprintf(f, "session_disposable[%s]\t= %s\n", s,
			    d->name);
}

void
appliance_container_lines(FILE *f, const char *s, const char *lang,
    const char *pids, const char *home, int resolv)
{
	/*
	 * The container's language and process limit; rescue, on the
	 * dom0's network, reads the resolver file the dom0's DHCP client
	 * writes, bound read-only.  Its home is read-write at
	 * /home/<session>: an image in the store (its label), or byol's
	 * directory (a path), bound there.
	 */
	fprintf(f,
	    "session_daemon[%s]\t= " SESSION_AGENT_PATH "\n"
	    "session_env[%s]\t= TERM=foot\n"
	    "session_env[%s]\t= LANG=%s\n"
	    "session_pids_max[%s]\t= %s\n"
	    "session_mem_max[%s]\t= 4G\n",
	    s, s, s, lang, s, pids, s);
	if (home[0] != '/')
		fprintf(f, "session_home[%s]\t= " SESSION_IMAGE_ROOT "/%s\n",
		    s, home);
	else
		fprintf(f, "session_mount[%s]\t= %s /home/%s rw\n"
		    "session_env[%s]\t= HOME=/home/%s\n", s, home, s, s, s);
	if (resolv)
		fprintf(f, "session_mount[%s]\t= " SESSION_RESOLV_PATH " "
		    SESSION_RESOLV_PATH " ro\n", s);
}

void
appliance_ws_lines(FILE *f, const char *s, unsigned int ws)
{
	unsigned int	n;

	for (n = 1; n <= INSTALL_WS_MAX; n++)
		if (ws & 1U << (n - 1))
			fprintf(f, "workspace_session[%u]\t= %s\n", n, s);
}

void
appliance_share_lines(FILE *f, const char *s)
{
	if (s != NULL)
		fprintf(f, "session_share[%s]\t= 1\n", s);
	else
		fprintf(f, "share_dir\t\t= " SESSION_SHARE_ROOT "\n"
		    "share_gid\t\t= %d\n", APPLIANCE_SHARE_GID);
}

/*
 * One slot's dom0.conf: the stick's keys and bar, less its test probes,
 * and its world.  A program is bound only when the world's package sets
 * bring it; foot always comes (the session essentials).  Every workspace
 * no VM session names spawns into the world, the session_default, where
 * the stick's, with no world, routes to host: the dom0 runs no program of
 * its own.  vms: each VM session's root, in order.  NULL on failure.
 */
static char *
slot_conf(const struct install_answer *ans, const struct install_world *w,
    const char *user, const char *root, const char *home, int slot,
    char *const *vms, char *const *shome)
{
	const struct install_shape_def	*d;
	char	*buf = NULL;
	size_t	 len = 0, i, k = 0;
	FILE	*f;
	int	 container = strcmp(w->isolation, "container") == 0, share;
	int	 rescue, px;

	if ((f = open_memstream(&buf, &len)) == NULL) {
		warn("open_memstream");
		return (NULL);
	}
	/* How many slots the world has: rescue removes it only whole. */
	fprintf(f, "# world_slots\t\t= %d\n", strchr(w->users, ',') != NULL ?
	    2 : 1);
	/* The fonts by the screen's density, read on the box at install. */
	px = fill_font_px("/sys");
	fprintf(f,
	    "modkey\t\t\t= Mod4\n"
	    "session_default\t\t= %s\n"
	    "bar_enabled\t\t= 1\n"
	    "bar_font\t\t= Terminus:style=Bold:pixelsize=%d\n"
	    "bar_format\t\t= %s:+E:+I   %%a %%b %%e  %%H:%%M %%Z\n"
	    "program[term]\t\t= foot -o font=Terminus:style=Bold:pixelsize=%d\n"
	    "bind[term]\t\t= MOD+Shift+Return\n", w->name, px, user, px);
	fprintf(f, "bind[poweroff]\t\t= XF86PowerOff\n");
	share = answer_world_shares(ans, w);
#ifdef APPLIANCE_RELEASE_PK_IS_TEST
	/*
	 * The test probes the full verifier drives (verify-appliance-usb.sh):
	 * laid down only by a swmtool built with the TEST release key, which
	 * says so at compile time and on every install -- a release build has
	 * none.  The kernel log left on swmdata at poweroff; MOD+Shift+F9 what
	 * the session sees mounted and whether its root takes a write;
	 * MOD+Shift+F10 its resolver file, routes, a ping of the gateway and
	 * the proof's qemu page; MOD+Shift+F11 a real name and page over TLS;
	 * MOD+Shift+F12 that page in firefox; MOD+Shift+F6 the hour by the
	 * session's clock, a line added to travel.log, the file the time
	 * travel leg reads back off each point; MOD+Shift+F5 the travel.log of
	 * the point F11 mounted at /points/<hour>.  Each into its home.  The
	 * apps the proof opens, when the world's sets bring them:
	 * MOD+Shift+F3 gvim, MOD+Shift+F4 firefox.  A sharing world's
	 * MOD+Shift+F8: the session in /share, named by its uid --
	 * its groups; the share's and every file's owner, group and mode,
	 * by number and by name; a file of its own the group may write
	 * (.pub) and one it may not (.priv); each file it reads and appends
	 * to -- into /share/<uid>.log, and every session's log into its home.
	 * And its MOD+Shift+F7: chmod and chgrp in /share -- its own file
	 * 640, to its own group (said), to group 0, back to the share's;
	 * every other's chmod and chgrp tried -- into /share/<uid>.cgl, and
	 * every session's into its home.  And its MOD+Shift+F2: the hot-plug
	 * disk as the session has it -- its mount, a line added to its
	 * hot.log, that file, the owner and mode of its top -- added to
	 * /share/hot.dlog, and that into its home as hot.probe.
	 */
	fprintf(f,
	    "boot_log\t\t= 1\n"
	    "program[probe]\t\t= sh -c 'cat /proc/self/mountinfo > "
	    "\"$HOME/mnt.probe\"; if touch /.probe 2>/dev/null; then echo "
	    "root-rw; else echo root-ro; fi >> \"$HOME/mnt.probe\"'\n"
	    "bind[probe]\t\t= MOD+Shift+F9\n"
	    "program[netprobe]\t= sh -c '{ cat /etc/resolv.conf "
	    "/proc/net/route; ping -c1 -W3 10.0.2.2; for i in 1 2 3 4 5 6 7 8 "
	    "9 10; do curl -s -m 3 http://10.0.2.100/ && break; sleep 1; "
	    "done; } > \"$HOME/net.probe\" 2>&1'\n"
	    "bind[netprobe]\t\t= MOD+Shift+F10\n"
	    "program[webprobe]\t= sh -c '{ getent hosts en.wikipedia.org; "
	    "curl -sS -m 20 -o /dev/null -w \"%%{http_code}\\n\" "
	    "https://en.wikipedia.org/wiki/Main_Page; } > \"$HOME/web.probe\" "
	    "2>&1'\n"
	    "bind[webprobe]\t\t= MOD+Shift+F11\n"
	    "program[wiki]\t\t= firefox https://en.wikipedia.org/wiki/"
	    "Main_Page\n"
	    "bind[wiki]\t\t= MOD+Shift+F12\n"
	    "program[travel]\t\t= sh -c 'date -u +%%Y%%m%%dT%%HZ >> "
	    "\"$HOME/travel.log\"'\n"
	    "bind[travel]\t\t= MOD+Shift+F6\n"
	    "program[pointprobe]\t= sh -c 'cat /points/*T??Z/travel.log > "
	    "\"$HOME/opened.probe\" 2>&1'\n"
	    "bind[pointprobe]\t= MOD+Shift+F5\n");
	if (answer_has_set(w->packages, "shell"))
		fprintf(f, "program[edit]\t\t= gvim\n"
		    "bind[edit]\t\t= MOD+Shift+F3\n");
	if (answer_has_set(w->packages, "firefox"))
		fprintf(f, "program[ff]\t\t= firefox\n"
		    "bind[ff]\t\t= MOD+Shift+F4\n");
	/* Short: a spawn's quoted argv is at most BUS_SPAWN_CMD_MAX. */
	if (share)
		fprintf(f,
		    "program[shareprobe]\t= sh -c 's=`id -u`;cd /share;umask 7;"
		    "touch $s.pub $s.priv;chmod 600 $s.priv;{ echo who $s "
		    "`id -G`;stat -c\"%%n %%u %%g %%a %%U %%G\" . *.p*;"
		    "for f in *.p*;do x=`cat $f`&&echo r $f $x;"
		    "echo $s>>$f&&echo w $f;done;}>$s.log 2>&1;"
		    "cat *.log>~/share.probe'\n"
		    "bind[shareprobe]\t= MOD+Shift+F8\n"
		    "program[chprobe]\t= sh -c 's=`id -u`;cd /share;f=$s.cg;"
		    "touch $f;{ chmod 640 $f;chgrp $s $f;"
		    "stat -c\"%%n %%a %%g\" $f;chgrp 0 $f;chgrp %d $f;"
		    "for o in *.cg;do [ $o = $f ]||{ chmod 666 $o;"
		    "chgrp $s $o;};done;stat -c\"%%n %%a %%g\" *.cg;}"
		    ">$s.cgl 2>&1;cat *.cgl>~/cg.probe'\n"
		    "bind[chprobe]\t\t= MOD+Shift+F7\n"
		    "program[hotprobe]\t= sh -c 'cd /share;umask 7;{ echo == "
		    "`id -u`;d=/run/disk;[ -d $d/1 ]&&d=$d/1;grep \" $d \" "
		    "/proc/mounts&&echo hot>>$d/hot.log;cat $d/hot.log;"
		    "stat -c\"%%u %%a\" $d;}>>hot.dlog 2>&1;"
		    "cp hot.dlog ~/hot.probe'\n"
		    "bind[hotprobe]\t\t= MOD+Shift+F2\n", APPLIANCE_SHARE_GID);
#endif
	if (strcmp(ans->allow_hotplug, "yes") == 0)
		fprintf(f, "allow_hotplug\t\t= 1\n");
	if (strcmp(ans->dev_vm, "yes") == 0)
		fprintf(f, "dev_vm\t\t\t= 1\n");
	/*
	 * A home's points, each hour: off.  The decoy's always: it has
	 * none, its VM's disk neither.
	 */
	if (strcmp(ans->points, "no") == 0 || strcmp(w->kind, "decoy") == 0)
		fprintf(f, "points\t\t\t= 0\n");
	/*
	 * A network: the net VM takes the NICs (net_uplink = auto), an A/B
	 * world's and the decoy's, whose nat VM it routes; the rescue world's
	 * is the dom0's lease, which finds no NIC: the dom0 kernel has no NIC
	 * driver, PCI or USB (kernel/host.fragment), so rescue updates by
	 * stick.
	 */
	if (strcmp(ans->network, "dhcp") == 0)
		fputs(strcmp(w->kind, "rescue") != 0 ?
		    "net_uplink\t\t= auto\n" : "dom0_net\t\t= dhcp\n", f);
	/*
	 * The rescue world's session is root, and runs alone (privsep.h), on
	 * the dom0's network, which the monitor pins: no net line of its
	 * own.
	 */
	rescue = strcmp(w->kind, "rescue") == 0;
	if (rescue)
		fprintf(f, "rescue\t\t\t= %s\n", w->name);
	/* Each session in the share only as asked: none by default. */
	appliance_session_lines(f, w->name, w->isolation, root, slot,
	    rescue ? NULL : w->net, 0, 0, strcmp(w->share, "yes") == 0, w->gpu);
	if (container)
		appliance_container_lines(f, w->name, w->lang, w->pids_max,
		    home, rescue);
	appliance_disposable_lines(f, w->name, w->disposables);
	for (i = 0; i < ans->nvm; i++) {
		if (strcmp(ans->vm[i].world, w->name) != 0)
			continue;
		k++;
		appliance_session_lines(f, ans->vm[i].name, ans->vm[i].kind,
		    *vms++, slot, ans->vm[i].net, (int)k, (int)k,
		    strcmp(ans->vm[i].share, "yes") == 0, ans->vm[i].gpu);
		if (strcmp(ans->vm[i].kind, "container") == 0)
			appliance_container_lines(f, ans->vm[i].name, w->lang,
			    w->pids_max, shome[k - 1], 0);
		appliance_disposable_lines(f, ans->vm[i].name,
		    ans->vm[i].disposables);
		appliance_ws_lines(f, ans->vm[i].name,
		    answer_ws(ans->vm[i].ws));
	}
	/* Each shape its sessions list, its root after theirs (vms). */
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++)
		if (answer_world_shape(ans, w, d->name))
			appliance_shape_lines(f, d, answer_shape(ans, d->name),
			    *vms++, strcmp(ans->network, "dhcp") == 0);
	if (share)
		appliance_share_lines(f, NULL);
	if (fclose(f) != 0) {
		warn("fclose");
		free(buf);
		return (NULL);
	}
	return (buf);
}

/* Each byol session a color of its own, the slots' in turn. */
_Static_assert(2 * (1 + INSTALL_SESSIONS_MAX) >= INSTALL_BYOL_SESSIONS_MAX,
    "a color for each byol session");

/* A container menu's default, as world_shape gives a world it. */
static const char *
menu_def(const char *key)
{
	const struct world_menu	*m;
	size_t			 i;

	for (i = 0; (m = world_menu(i)) != NULL; i++)
		if (!m->vm && strcmp(m->key, key) == 0)
			break;
	return (m->def);
}

void
appliance_byol_session(FILE *f, const struct install_session *s, int u,
    int slot, int c, const char *lang)
{
	char	root[PATH_MAX], home[PATH_MAX];

	plan_byol_paths(s, root, home, sizeof(root));
	appliance_session_lines(f, s->name, s->kind, root, slot, s->net, u, c,
	    strcmp(s->share, "yes") == 0, NULL);
	if (strcmp(s->kind, "container") == 0)
		appliance_container_lines(f, s->name, lang,
		    menu_def("world_pids_max"), home, 0);
	appliance_disposable_lines(f, s->name, s->disposables);
	appliance_ws_lines(f, s->name, answer_ws(s->ws));
}

/*
 * byol's swm-wl.conf: the host the default session, natural scrolling,
 * byol_peers with peers = yes, and each session as a world's is
 * (appliance_session_lines), at its path: its uid by its place, a
 * container's language the keyboard's, its process limit its menu's
 * default.  NULL on failure.
 */
char *
appliance_byol_conf(const struct install_answer *ans)
{
	const struct install_session	*s;
	const struct install_shape_def	*d;
	char				*buf = NULL;
	char				 root[PATH_MAX];
	size_t				 len = 0, i;
	FILE				*f;
	int				 n = 1 + INSTALL_SESSIONS_MAX;
	int				 share = 0, px;

	if ((f = open_memstream(&buf, &len)) == NULL) {
		warn("open_memstream");
		return (NULL);
	}
	fputs("# scrotwmos byol -- written by swmtool install.\n"
	    "modkey\t\t\t= Mod4\n"
	    "session_default\t\t= host\n"
	    "natural_scroll\t\t= 1\n"
	    "autorun\t\t\t= ws[-1]:swayidle -w timeout 300 swaylock\n"
	    "autorun\t\t\t= ws[-1]:/etc/scrotwmos/lock-start\n"
	    "bar_enabled\t\t= 1\n", f);
	/* The fonts by the screen's density, as a dom0 world's (slot_conf). */
	px = fill_font_px("/sys");
	fprintf(f, "bar_font\t\t= Terminus:style=Bold:pixelsize=%d\n"
	    "program[term]\t\t= foot -o font=Terminus:style=Bold:pixelsize=%d\n"
	    "bind[term]\t\t= MOD+Shift+Return\n", px, px);
	for (i = 0; i < ans->nsession; i++) {
		s = &ans->session[i];
		appliance_byol_session(f, s, (int)i, (int)i / n, (int)i % n,
		    answer_lang(ans->keyboard));
		share |= strcmp(s->share, "yes") == 0;
	}
	/* Each shape a session lists, on its disk (plan_byol_sessions). */
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++) {
		if (!answer_shape_listed(ans, d->name))
			continue;
		plan_byol_disk(d->name, root, sizeof(root));
		appliance_shape_lines(f, d, answer_shape(ans, d->name), root,
		    strcmp(ans->network, "dhcp") == 0);
	}
	if (share)
		appliance_share_lines(f, NULL);
	if (ans->peers != NULL && strcmp(ans->peers, "yes") == 0)
		fputs("byol_peers\t\t= 1\n", f);
	if (fclose(f) != 0) {
		warn("fclose");
		free(buf);
		return (NULL);
	}
	return (buf);
}

/* A NULL-terminated argv of the n words, each copied; NULL on failure. */
static char **
argv_of(size_t n, ...)
{
	char	**av;
	va_list	  ap;
	size_t	  i;

	if ((av = calloc(n + 1, sizeof(*av))) == NULL) {
		warn("calloc");
		return (NULL);
	}
	va_start(ap, n);
	for (i = 0; i < n; i++)
		if ((av[i] = strdup(va_arg(ap, const char *))) == NULL) {
			warn("strdup");
			break;
		}
	va_end(ap);
	if (i < n) {
		while (i > 0)
			free(av[--i]);
		free(av);
		return (NULL);
	}
	return (av);
}

/*
 * Add image n: its label, world, kind and fill.  A kernel store has no
 * label: provision names it by its world's master.  Its size is
 * swmdata's, set at the lay-down (thin: it grows only as it is written).
 */
static int
add_image(struct appliance *a, size_t w, char *label, int home, int kernels,
    char **fill)
{
	size_t	n = a->in.nimage;

	if ((label == NULL && !kernels) || fill == NULL ||
	    n == PROVISION_IMAGES_MAX) {
		if (n == PROVISION_IMAGES_MAX)
			warnx("more than %d images", PROVISION_IMAGES_MAX);
		free(label);
		if (fill != NULL) {
			size_t	i;

			for (i = 0; fill[i] != NULL; i++)
				free(fill[i]);
			free(fill);
		}
		return (-1);
	}
	a->label[n] = label;
	a->fill[n] = fill;
	a->image[n].world = w;
	a->image[n].label = label;
	a->image[n].home = home;
	a->image[n].kernels = kernels;
	a->image[n].fill = (const char *const *)fill;
	a->in.nimage++;
	return (0);
}

/* An image name must be a valid image label. */
_Static_assert(2 * APPLIANCE_LABEL_BYTES <= SESSION_IMAGE_LABEL_MAX,
    "an image name is an image label");

/*
 * A new image's name: APPLIANCE_LABEL_BYTES random bytes in hex.  The
 * name derives the image's key (keys_data_key(master, name)), so no name
 * is ever made twice, and it names no world and counts nothing: every
 * world holds the disk key, the decoy too, and sees the store's names.
 * NULL on failure, said.
 */
char *
label_new(void)
{
	uint8_t	 r[APPLIANCE_LABEL_BYTES];
	char	*l;
	size_t	 i;

	if (keys_random(r, sizeof(r)) != 0) {
		warnx("no entropy for image name");
		return (NULL);
	}
	if ((l = malloc(2 * sizeof(r) + 1)) == NULL) {
		warn("malloc");
		return (NULL);
	}
	for (i = 0; i < sizeof(r); i++)
		(void)snprintf(l + 2 * i, 3, "%02x", r[i]);
	return (l);
}

int
appliance_room(const char *disk, unsigned long long disk_bytes,
    unsigned long esp_mib, unsigned long swap_mib, unsigned long long min,
    const char *what)
{
	const unsigned long long	mib = 1ULL << 20;
	/* A MiB before the ESP, and one for the backup GPT at the end. */
	unsigned long long		used = 2 * mib + esp_mib * mib +
					    swap_mib * mib;

	if (disk_bytes >= used + min)
		return (0);
	warnx("disk %s: %llu MiB leave no room for %s beside ESP (%lu "
	    "MiB) and swap (%lu MiB)%s", disk, disk_bytes / mib, what, esp_mib,
	    swap_mib, swap_mib != 0 ? ": answer smaller swap" : "");
	return (-1);
}

unsigned long
appliance_swap_mib(const char *swap, unsigned long long ram)
{
	const unsigned long long	mib = 1ULL << 20, gib = 1ULL << 30;
	unsigned long long		b;
	char				*end;

	if (strcmp(swap, "none") == 0)
		return (0);
	if (strcmp(swap, "auto") == 0) {
		b = ram + ram / 10;
		b = (b + gib - 1) / gib * gib;
		if (b < gib)
			b = gib;
	} else
		b = strtoull(swap, &end, 10) * (*end == 'G' ? gib : mib);
	return ((unsigned long)(b / mib));
}

/*
 * The disk's layout, a->layout: the ESP (sized for the slots), swap as the
 * answer says (appliance_swap_mib), filled or not as the answer says,
 * swmdata the rest but the ESP's twin after it, the ESP's size;
 * swmdata must hold APPLIANCE_SWMDATA_MIN_BYTES; and the partitions'
 * names.  0, or -1.
 */
static int
layout_of(const struct install_answer *ans, const struct appliance_target *t,
    struct appliance *a)
{
	const unsigned long long	mib = 1ULL << 20;
	unsigned long long		swap;

	a->layout.esp_mib = appliance_esp_mib(a);
	a->layout.swap_mib = appliance_swap_mib(ans->swap, t->ram_bytes);
	swap = (unsigned long long)a->layout.swap_mib * mib;
	a->layout.swap_fill = strcmp(ans->swap_fill, "yes") == 0;
	/*
	 * A MiB before the ESP, and one for the backup GPT at the end;
	 * after swmdata, the ESP's twin, the ESP's size.
	 */
	if (appliance_room(t->disk, t->disk_bytes, a->layout.esp_mib,
	    a->layout.swap_mib, APPLIANCE_SWMDATA_MIN_BYTES +
	    a->layout.esp_mib * mib, "swmdata and ESP's twin") != 0)
		return (-1);
	a->layout.esp = part_name(t->disk, 1);
	a->layout.swap = swap != 0 ? part_name(t->disk, 2) : NULL;
	a->layout.swmdata = part_name(t->disk, swap != 0 ? 3 : 2);
	a->layout.twin = part_name(t->disk, swap != 0 ? 4 : 3);
	return (0);
}

int
appliance_compute(const struct install_answer *ans,
    const struct appliance_target *t, struct appliance *a)
{
	a->diskfd = -1;
	/* The layouts the release compiled. */
	if ((a->keymap = appliance_keymap_path(a->media.keymaps,
	    ans->keyboard)) == NULL) {
		warnx("keyboard %s: install media has no such layout",
		    ans->keyboard);
		return (-1);
	}
	if ((a->kbd = strdup(ans->keyboard)) == NULL) {
		warn("strdup");
		return (-1);
	}
	if (strcmp(ans->timezone, "UTC") != 0) {
		warnx("timezone %s: dom0 with worlds runs UTC (zone of "
		    "its own is not laid down yet)", ans->timezone);
		return (-1);
	}
	if ((a->disk = strdup(t->disk)) == NULL ||
	    (a->esp = strdup(t->esp)) == NULL) {
		warn("strdup");
		return (-1);
	}
	if (appliance_worlds(ans, t->fill, "root", a) != 0 ||
	    appliance_layout(ans, t, a) != 0)
		return (-1);
	a->in.release_pk = release_pk;
	a->in.esp = a->esp;
	a->in.kbd = a->kbd;
	/* The one time every file of the install is given. */
	return (provision_now(&a->in.stamp));
}

int
appliance_layout(const struct install_answer *ans,
    const struct appliance_target *t, struct appliance *a)
{
	free(a->layout.esp);
	free(a->layout.swap);
	free(a->layout.swmdata);
	free(a->layout.twin);
	free(a->layout.backup);
	free(a->layout.backup_uuid);
	memset(&a->layout, 0, sizeof(a->layout));
	if (layout_of(ans, t, a) != 0)
		return (-1);
	a->in.swmdata = a->layout.swmdata;
	/* The backup disk, made one xfs of its UUID by the format step. */
	if (t->backup != NULL && ((a->layout.backup = strdup(t->backup)) ==
	    NULL || (a->layout.backup_uuid = strdup(t->backup_uuid)) ==
	    NULL)) {
		warn("strdup");
		return (-1);
	}
	a->in.backup_uuid = a->layout.backup_uuid;
	return (0);
}

int
appliance_worlds(const struct install_answer *ans, const char *fill,
    const char *how, struct appliance *a)
{
	char		 uidstr[16], gidstr[16];
	size_t		 w, i, n;

	(void)snprintf(uidstr, sizeof(uidstr), "%d", APPLIANCE_SESSION_UID);
	for (w = 0; w < ans->nworld; w++) {
		const struct install_world	*aw = &ans->world[w];
		const struct install_shape_def	*d;
		const struct install_shape	*sh;
		struct prov_world		*pw = &a->world[w];
		const char			*u = aw->users;
		int				 container;
		char				*home = NULL, suid[16];
		char				*shome[INSTALL_SESSIONS_MAX];
		size_t				 ns = 0, si, r, k;

		if (w == PROV_WORLDS_MAX) {
			warnx("more than %d worlds", PROV_WORLDS_MAX);
			return (-1);
		}
		container = strcmp(aw->isolation, "container") == 0;
		pw->home = container;
		/* Its home's backup place, an A/B world's (backup_disk). */
		pw->backup = answer_world_backup(ans, aw) ? aw->name : NULL;
		pw->share = answer_world_shares(ans, aw);
		if (container && (home = label_new()) == NULL)
			return (-1);
		/* A container session's home, by its place among the world's. */
		for (si = 0; si < ans->nvm && ns < INSTALL_SESSIONS_MAX; si++)
			if (strcmp(ans->vm[si].world, aw->name) == 0 &&
			    (shome[ns++] = strcmp(ans->vm[si].kind,
			    "container") != 0 ? NULL : label_new()) == NULL &&
			    strcmp(ans->vm[si].kind, "container") == 0)
				return (-1);
		/* The world's root, then each session's: one, its slots'. */
		r = a->in.nimage;
		for (k = 0; k <= ans->nvm; k++) {
			if ((k == 0 || strcmp(ans->vm[k - 1].world,
			    aw->name) == 0) && add_image(a, w,
			    label_new(), 0, 0, argv_of(11, fill, "fill",
			    how, ans->repo, a->media.repo, a->media.kernels,
			    k > 0 ?
			    ans->vm[k - 1].name : aw->name,
			    k > 0 ? ans->vm[k - 1].packages : aw->packages,
			    k > 0 ? ans->vm[k - 1].apps : aw->apps,
			    (k == 0 ? container :
			    strcmp(ans->vm[k - 1].kind, "container") ==
			    0) ? "home" : "nohome", aw->lang != NULL ?
			    aw->lang : answer_lang(ans->keyboard))) != 0) {
				free(home);
				return (-1);
			}
		}
		/* Each shape its sessions list: a root after theirs. */
		for (k = 0; (d = answer_shape_def(k)) != NULL; k++) {
			if (!answer_world_shape(ans, aw, d->name))
				continue;
			sh = answer_shape(ans, d->name);
			if (add_image(a, w, label_new(), 0, 0, argv_of(11, fill,
			    "fill", how, ans->repo, a->media.repo,
			    a->media.kernels, d->name, sh->packages, sh->apps,
			    "nohome", aw->lang != NULL ? aw->lang :
			    answer_lang(ans->keyboard))) != 0) {
				free(home);
				return (-1);
			}
		}
		for (i = 0; *u != '\0'; i++) {
			size_t		 ulen = strcspn(u, ",");
			struct prov_slot *s;

			if (i == PROV_SLOTS_MAX ||
			    (n = a->nslot) == KEYS_MAX_SLOTS) {
				warnx("world %s: too many slots", aw->name);
				free(home);
				return (-1);
			}
			s = &pw->slot[i];
			if ((a->user[n] = strndup(u, ulen)) == NULL) {
				warn("strndup");
				free(home);
				return (-1);
			}
			u += ulen + (u[ulen] == ',');
			a->nslot++;
			pw->nslot = i + 1;
			if ((a->conf[n] = slot_conf(ans, aw, a->user[n],
			    a->label[r], home, (int)i, &a->label[r + 1],
			    shome)) == NULL ||
			    asprintf(&a->fstab[n], "LABEL=%s %s xfs "
			    "rw,noexec,crypt\n", SESSION_SWMDATA_LABEL,
			    SESSION_SWMDATA_ROOT) < 0 ||
			    (a->host[n] = strdup(ans->hostname)) == NULL) {
				warnx("world %s: config", aw->name);
				free(home);
				return (-1);
			}
			s->user = a->user[n];
			s->image = a->media.image;
			s->imagelen = a->media.imagelen;
			s->config.f[KEYS_CONFIG_CONF] = (uint8_t *)a->conf[n];
			s->config.len[KEYS_CONFIG_CONF] = strlen(a->conf[n]);
			s->config.f[KEYS_CONFIG_FSTAB] = (uint8_t *)a->fstab[n];
			s->config.len[KEYS_CONFIG_FSTAB] =
			    strlen(a->fstab[n]);
			s->config.f[KEYS_CONFIG_HOST] = (uint8_t *)a->host[n];
			s->config.len[KEYS_CONFIG_HOST] = strlen(a->host[n]);
		}
		/* The world's home, from /etc/skel, the session uid's. */
		if (container && add_image(a, w, home, 1, 0,
		    argv_of(4, fill, "fill", "home", uidstr)) != 0)
			return (-1);
		/* Each container session's home of its own, its uid's. */
		for (si = 0; si < ns; si++) {
			if (shome[si] == NULL)
				continue;
			(void)snprintf(suid, sizeof(suid), "%d",
			    APPLIANCE_SESSION_UID + (int)si + 1);
			if (add_image(a, w, shome[si], 1, 0, argv_of(4, fill,
			    "fill", "home", suid)) != 0)
				return (-1);
		}
		/* Its share, its sessions' alone: root's, the group's. */
		if (pw->share) {
			(void)snprintf(gidstr, sizeof(gidstr), "%d",
			    APPLIANCE_SHARE_GID);
			if (add_image(a, w, label_new(), 0, 0, argv_of(4, fill,
			    "fill", "share", gidstr)) != 0)
				return (-1);
			a->image[a->in.nimage - 1].share = 1;
		}
	}
	/*
	 * Each world's kernel store, the release's VM kernels laid in it:
	 * after every world's own images.
	 */
	for (w = 0; w < ans->nworld; w++)
		if (add_image(a, w, NULL, 0, 1, argv_of(4, fill, "fill",
		    "kernels", a->media.kernels)) != 0)
			return (-1);
	a->in.worlds = a->world;
	a->in.nworld = ans->nworld;
	a->in.images = a->image;
	return (0);
}

/* The slot whose username is user, or -1. */
static int
slot_of(const struct appliance *a, const char *user)
{
	size_t	i;

	for (i = 0; i < a->nslot; i++)
		if (strcmp(a->user[i], user) == 0)
			return ((int)i);
	return (-1);
}

/*
 * Keep s as slot n's password, in locked memory; s is wiped either way.  A
 * short one is taken, and said to be a bad idea (INSTALL_PASSPHRASE_ADVISE);
 * one provision refuses in a's layout is refused (provision_pass_bad).
 */
static int
keep_pass(struct appliance *a, size_t n, char *s)
{
	const char	*why;
	size_t		 len = strlen(s);

	if ((why = provision_pass_bad(s, a->kbd)) != NULL) {
		warnx("password %zu refused: %s", n + 1, why);
		explicit_bzero(s, len);
		return (-1);
	}
	provision_pass_weak(s);
	if ((a->pass[n] = malloc(len + 1)) == NULL) {
		warn("malloc");
		explicit_bzero(s, len);
		return (-1);
	}
	(void)mlock(a->pass[n], len + 1);	/* best effort, as the LUKS one */
	memcpy(a->pass[n], s, len + 1);
	explicit_bzero(s, len);
	return (0);
}

char *
appliance_passfile(const char *flag, const char *file)
{
	struct stat	 sb;
	char		*buf = NULL;
	size_t		 len = 0;
	ssize_t		 r;
	int		 fd, in = strcmp(file, "-") == 0;

	/*
	 * "-" is the standard input.  A path is opened O_NONBLOCK: a FIFO
	 * fails the regular-file check, it does not hang.
	 */
	if (in)
		fd = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 0);
	else
		fd = open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		warn("%s %s", flag, file);
		return (NULL);
	}
	if (fstat(fd, &sb) != 0) {
		warn("%s %s", flag, file);
		goto fail;
	}
	/*
	 * The standard input's pipe has no owner or mode to check: its
	 * writer is the caller.  A FIFO by path is refused: a reader that
	 * opens before its writer reads an empty end.
	 */
	if (!(in && S_ISFIFO(sb.st_mode)) &&
	    (!S_ISREG(sb.st_mode) || sb.st_uid != geteuid() ||
	    (sb.st_mode & 077) != 0 || sb.st_size > APPLIANCE_PASSFILE_MAX)) {
		warnx("%s %s: pipe on -, or regular file of "
		    "installer's own, mode 0600 or less, at most %d bytes",
		    flag, file, APPLIANCE_PASSFILE_MAX);
		goto fail;
	}
	if ((buf = malloc(APPLIANCE_PASSFILE_MAX + 1)) == NULL) {
		warn("malloc");
		goto fail;
	}
	(void)mlock(buf, APPLIANCE_PASSFILE_MAX + 1);
	/* To its end: one that grew past the cap is refused, not cut. */
	while ((r = read(fd, buf + len, APPLIANCE_PASSFILE_MAX + 1 - len)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			warn("%s %s", flag, file);
			goto fail;
		}
		len += (size_t)r;
		if (len > APPLIANCE_PASSFILE_MAX) {
			warnx("%s %s: over %d bytes", flag, file,
			    APPLIANCE_PASSFILE_MAX);
			goto fail;
		}
	}
	buf[len] = '\0';
	(void)close(fd);
	return (buf);
fail:
	appliance_passfile_free(buf);
	(void)close(fd);
	return (NULL);
}

void
appliance_passfile_free(char *buf)
{
	if (buf == NULL)
		return;
	explicit_bzero(buf, APPLIANCE_PASSFILE_MAX + 1);
	(void)munlock(buf, APPLIANCE_PASSFILE_MAX + 1);
	free(buf);
}

int
appliance_passline(char **cur, char **user, char **pass)
{
	char	*line = *cur, *next, *sp;

	if (*line == '\0')
		return (0);
	if ((next = strchr(line, '\n')) != NULL)
		*next++ = '\0';
	else
		next = line + strlen(line);
	*cur = next;
	if (line[0] != '\0' && line[strlen(line) - 1] == '\r')
		line[strlen(line) - 1] = '\0';
	if ((sp = strchr(line, ' ')) == NULL)
		return (-1);
	*sp++ = '\0';
	*user = line;
	*pass = sp;
	return (1);
}

/*
 * The passwords from file (appliance_passfile): "username password" lines,
 * bound by name.  Errors name a line or a slot by number, never a
 * username: a capture of the console must not list the worlds.
 */
static int
passwords_file(struct appliance *a, const char *file)
{
	char	*buf, *cur, *user, *pass;
	size_t	 n;
	int	 i, got, rc = -1;

	if ((buf = appliance_passfile("--passwords", file)) == NULL)
		return (-1);
	for (n = 1, cur = buf; (got = appliance_passline(&cur, &user,
	    &pass)) != 0; n++) {
		if (got < 0) {
			warnx("--passwords: line %zu: not \"username password\"",
			    n);
			goto out;
		}
		if ((i = slot_of(a, user)) < 0) {
			warnx("--passwords: line %zu: no world has that "
			    "username", n);
			goto out;
		}
		if (a->pass[i] != NULL) {
			warnx("--passwords: line %zu: login %d named again", n,
			    i + 1);
			goto out;
		}
		if (keep_pass(a, (size_t)i, pass) != 0)
			goto out;
	}
	for (n = 0; n < a->nslot; n++)
		if (a->pass[n] == NULL) {
			warnx("--passwords: no password for login %zu", n + 1);
			goto out;
		}
	rc = 0;
out:
	appliance_passfile_free(buf);
	return (rc);
}

/*
 * The passwords from the terminal: each asked twice, echo off.  One that
 * provision would refuse (provision_pass_bad) is asked again at once, not
 * after every slot; the refusal names the slot by number, never what was
 * typed.
 */
static int
passwords_tty(struct appliance *a)
{
	char	*p1;
	size_t	 n;

	appliance_altgr_note(a->kbd);
	for (n = 0; n < a->nslot; n++) {
		if ((p1 = appliance_ask_password(a->user[n], a->kbd)) == NULL)
			return (-1);
		if (keep_pass(a, n, p1) != 0) {
			free(p1);
			return (-1);
		}
		free(p1);
	}
	return (0);
}

void
appliance_altgr_note(const char *kbd)
{
	if (kbd != NULL && strcmp(kbd, "us") != 0)
		fprintf(stderr, "At the boot, AltGr does not work: a "
		    "password must not need it.\n");
}

char *
appliance_ask_password(const char *user, const char *kbd)
{
	char		 prompt[KEYS_WORLD_USER_MAX + 32], *p1, *p2;
	const char	*why;
	int		 same;

	for (;;) {
		if (user == NULL)
			(void)snprintf(prompt, sizeof(prompt),
			    "New password? (will not echo)");
		else
			(void)snprintf(prompt, sizeof(prompt),
			    "Password for %s? (will not echo)", user);
		if ((p1 = ask_secret(prompt)) == NULL)
			return (NULL);
		if ((why = provision_pass_bad(p1, kbd)) != NULL) {
			explicit_bzero(p1, strlen(p1));
			free(p1);
			/* Never the username: a dom0's picks a world. */
			say("Password refused: %s.", why);
			continue;
		}
		if (user == NULL)
			(void)snprintf(prompt, sizeof(prompt),
			    "New password? (again)");
		else
			(void)snprintf(prompt, sizeof(prompt),
			    "Password for %s? (again)", user);
		if ((p2 = ask_secret(prompt)) == NULL) {
			explicit_bzero(p1, strlen(p1));
			free(p1);
			return (NULL);
		}
		same = strcmp(p1, p2) == 0;
		explicit_bzero(p2, strlen(p2));
		free(p2);
		if (same)
			return (p1);
		explicit_bzero(p1, strlen(p1));
		free(p1);
		say("Passwords do not match.");
	}
}

int
appliance_passwords(struct appliance *a, const char *file, int batch)
{
	size_t	w, i, n = 0;

	if (file != NULL) {
		if (passwords_file(a, file) != 0)
			return (-1);
	} else if (!batch && isatty(STDIN_FILENO)) {
		if (passwords_tty(a) != 0)
			return (-1);
	} else {
		warnx("no --passwords file%s", batch ? " (--batch never asks)" :
		    ", and no terminal to ask on");
		return (-1);
	}
	/* The slots are numbered world by world, as appliance_compute. */
	for (w = 0; w < a->in.nworld; w++)
		for (i = 0; i < a->world[w].nslot; i++)
			a->world[w].slot[i].pass = a->pass[n++];
	return (0);
}

int
appliance_totp(struct appliance *a, int batch)
{
	uint8_t	*sec, *stub;
	size_t	 n, flen;
	int	 ok;

	if (batch || !tty_ok()) {
		warnx("totp: no tty; codes not offered");
		return (0);
	}
	if (ask_yes("Set up phone codes for the boot?", 0) != 1)
		return (0);
	if (rtc_off()) {
		printf("Phone codes off. To turn them on later: swmtool totp "
		    "on, from the stick.\n");
		return (0);
	}
	if ((a->totp = malloc(TPM2_SEALED_MAX)) == NULL) {
		warn("malloc");
		return (-1);
	}
	if ((sec = provision_pages(KEYS_TOTP_BOX_LEN, "TOTP secrets")) ==
	    NULL)
		return (-1);
	stub = provision_read(AT_FDCWD, a->media.stub, "stub", 1,
	    a->media.stubsize, &n);
	ok = stub != NULL && keys_random(sec, KEYS_TOTP_BOX_LEN) == 0 &&
	    totp_phone("dom0-boot", "dom0-login", sec) == 0 &&
	    tpm_totp_sealed(stub, n, sec, a->totp, &flen) == 0;
	provision_pages_free(sec, KEYS_TOTP_BOX_LEN);
	free(stub);
	if (!ok) {
		printf("Phone codes off. To turn them on later: swmtool totp "
		    "on, from the stick.\n");
		free(a->totp);
		a->totp = NULL;
		return (0);
	}
	a->in.totp = a->totp;
	a->in.totp_len = flen;
	printf("Phone codes on.\n");
	return (0);
}

/*
 * The ESP for a stub of stub bytes and nslot slots, each with a signed
 * image of image bytes and its config sealed, and nworld worlds, each with
 * its disk and home keys sealed, and keys.wrap: a quarter again for the
 * filesystem, and room for one more image, since every stamp of the ESP
 * writes each file again through a copy beside it (provision_stamp_tree)
 * and an image is the largest; in MiB rounded up, and never under
 * APPLIANCE_ESP_MIN_MIB.
 */
static unsigned long
esp_mib(unsigned long long stub, unsigned long long image,
    unsigned long long nslot, unsigned long long nworld, unsigned long long fw)
{
	unsigned long long	b;

	b = stub + nslot * (image + KEYS_CONFIG_MAX + 2 * KEYS_BLOB_OVERHEAD) +
	    nworld * 2 * (KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD) +
	    KEYS_WRAP_WIRE_LEN + (fw != 0 ? fw + KEYS_BLOB_OVERHEAD : 0);
	b = (b + b / 4 + image + KEYS_BLOB_OVERHEAD + (1ULL << 20) - 1) >> 20;
	return (b < APPLIANCE_ESP_MIN_MIB ? APPLIANCE_ESP_MIN_MIB :
	    (unsigned long)b);
}

unsigned long
appliance_esp_mib(const struct appliance *a)
{
	return (esp_mib(a->media.stubsize, a->media.imagelen, a->nslot,
	    a->in.nworld, a->in.fw_len));
}

/*
 * Zero bytes of the block device fd from off: BLKZEROOUT, the kernel's own
 * (no tool).  0, or -1 said.
 */
static int
zero_out(int fd, const char *what, unsigned long long off,
    unsigned long long bytes)
{
	uint64_t	range[2] = { off, bytes };

	if (bytes != 0 && ioctl(fd, BLKZEROOUT, range) != 0) {
		warn("zero %s", what);
		return (-1);
	}
	return (0);
}

/*
 * Partition n of the held disk, part, zeroed: only when the kernel says
 * it is there, and, with name, has that GPT name.  At most the largest
 * ESP this installer lays down is zeroed (every slot, every blob at its
 * cap), written through the held disk itself, not a name.  0, or -1.
 */
static int
shred_part(struct appliance *a, const char *part, int n, const char *name)
{
	unsigned long long	start, len, cap;
	char			self[32], what[32];
	int			fd, rc;

	if (disk_part_extent(a->diskfd, part, n, name, &start, &len) != 0)
		return (0);
	cap = (unsigned long long)esp_mib(KEYS_BOOT_BLOB_MAX,
	    KEYS_BOOT_BLOB_MAX, KEYS_MAX_SLOTS, KEYS_MAX_SLOTS,
	    KEYS_FIRMWARE_MAX) << 20;
	if (len * 512 > cap)
		len = cap / 512;
	(void)snprintf(self, sizeof(self), "/proc/self/fd/%d", a->diskfd);
	if ((fd = open(self, O_WRONLY | O_CLOEXEC)) < 0) {
		warn("%s", a->disk);
		return (-1);
	}
	(void)snprintf(what, sizeof(what), "old partition %d", n);
	rc = zero_out(fd, what, start * 512, len * 512);
	(void)close(fd);
	return (rc);
}

int
appliance_shred(void *arg)
{
	struct appliance	*a = arg;
	char			*twin;
	int			 n, rc;

	/*
	 * Before the new table replaces them: partition 1, an old install's
	 * ESP, not whatever another system put first; and its twin, the
	 * last partition by its GPT name, 3 or 4 by the old swap.
	 */
	rc = shred_part(a, a->layout.esp, 1, NULL);
	for (n = 3; n <= 4; n++) {
		twin = part_name(a->disk, n);
		if (shred_part(a, twin, n, INSTALL_PART_TWIN) != 0)
			rc = -1;
		free(twin);
	}
	return (rc);
}

/* The partition path zeroed whole: what an old install left is gone. */
static int
zero_part(const char *path)
{
	uint64_t	bytes;
	int		fd, rc;

	if ((fd = open(path, O_WRONLY | O_EXCL | O_CLOEXEC)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if (ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
		warn("size of %s", path);
		(void)close(fd);
		return (-1);
	}
	rc = zero_out(fd, path, 0, bytes);
	(void)close(fd);
	return (rc);
}

int
appliance_parts(void *arg)
{
	struct appliance	*a = arg;
	unsigned long long	 esp = a->layout.esp_mib * 2048ULL;
	unsigned long long	 swap = a->layout.swap_mib * 2048ULL;
	unsigned long long	 data = 2048 + esp + swap, twin;
	uint64_t		 bytes;

	/*
	 * Each new partition the held disk's, by the kernel, and where the
	 * layout put it (in sectors; the ESP from 1 MiB, the twin a MiB
	 * before the disk's end, swmdata between): a table the kernel did
	 * not re-read keeps the old ones' numbers and names, and nothing
	 * may be written to those.
	 */
	if (ioctl(a->diskfd, BLKGETSIZE64, &bytes) != 0) {
		warn("size of %s", a->disk);
		return (-1);
	}
	twin = ((bytes >> 20) - 1 - a->layout.esp_mib) * 2048ULL;
	if (twin <= data || !disk_part_of(a->diskfd, a->layout.esp, 1, 2048,
	    esp) || (a->layout.swap != NULL && !disk_part_of(a->diskfd,
	    a->layout.swap, 2, 2048 + esp, swap)) ||
	    !disk_part_of(a->diskfd, a->layout.swmdata, a->layout.swap !=
	    NULL ? 3 : 2, data, twin - data) ||
	    !disk_part_of(a->diskfd, a->layout.twin, a->layout.swap != NULL ?
	    4 : 3, twin, esp)) {
		warnx("%s: partitions are not ones laid out", a->disk);
		return (-1);
	}
	return (zero_part(a->layout.esp) != 0 || zero_part(a->layout.twin) !=
	    0 ? -1 : 0);
}

/*
 * The vfat partition dev flushed: vfat has no sync_fs, so what its
 * unmount wrote (the directories, the FAT, the clean bit) reaches the
 * disk only with a flush of the device itself.  0, or -1 said.
 */
static int
vfat_flush(const char *dev)
{
	int	fd, rc = 0;

	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0 || fsync(fd) != 0) {
		warn("flush %s", dev);
		rc = -1;
	}
	if (fd >= 0)
		(void)close(fd);
	return (rc);
}

int
appliance_vfat_copy(int srcfd, const char *dev, const struct timespec ts[2])
{
	char	mnt[] = PROVISION_MNT_TEMPLATE;
	int	fd, rc = -1;

	if (mkdtemp(mnt) == NULL) {
		warn("mkdtemp %s", mnt);
		return (-1);
	}
	if (mount(dev, mnt, "vfat", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) !=
	    0) {
		warn("mount %s", dev);
		(void)rmdir(mnt);
		return (-1);
	}
	if ((fd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0)
		warn("%s", mnt);
	else {
		rc = provision_tree_copy(srcfd, fd, ts);
		(void)close(fd);
	}
	if (umount2(mnt, UMOUNT_NOFOLLOW) != 0) {
		warn("umount %s", mnt);
		return (-1);
	}
	(void)rmdir(mnt);
	return (vfat_flush(dev) != 0 ? -1 : rc);
}

int
appliance_esp_close(int espfd, const struct timespec ts[2], int need)
{
	struct stat	sb;
	char		twin[64];

	if (provision_stamp_tree(espfd, ts) != 0)
		return (-1);
	if (fstat(espfd, &sb) != 0 || disk_part_beside(sb.st_dev,
	    INSTALL_PART_TWIN, twin, sizeof(twin)) != 0) {
		if (need) {
			warnx("ESP's twin: none beside ESP");
			return (-1);
		}
		return (0);
	}
	/* Never a commit point: the next close copies the whole ESP again. */
	if (appliance_vfat_copy(espfd, twin, ts) != 0) {
		if (need)
			return (-1);
		warnx("ESP's twin is not written: next change to "
		    "ESP writes it");
	}
	return (0);
}

/* The paths appliance_esp_boot lays under esp.  0, or -1 said. */
static int
esp_paths(const char *esp, char dir[PATH_MAX], char boot[PATH_MAX],
    char espkm[PATH_MAX])
{
	if (snprintf(dir, PATH_MAX, "%s/" APPLIANCE_ESP_BOOT_DIR, esp) >=
	    PATH_MAX || snprintf(boot, PATH_MAX, "%s/" APPLIANCE_ESP_LOADER,
	    dir) >= PATH_MAX || snprintf(espkm, PATH_MAX, "%s/" KEYS_KEYMAP_ESP,
	    esp) >= PATH_MAX) {
		warnx("%s: too long", esp);
		return (-1);
	}
	return (0);
}

int
appliance_esp_boot(const struct appliance *a, const char *esp)
{
	char	 dir[PATH_MAX], boot[PATH_MAX], espkm[PATH_MAX];
	int	 rc = -1, fd;

	if (esp_paths(esp, dir, boot, espkm) != 0)
		return (-1);
	if (copy_file(a->keymap, AT_FDCWD, espkm, 0644) == 0 &&
	    mkdirs(dir, 0755) == 0 &&
	    copy_file(a->media.stub, AT_FDCWD, boot, 0644) == 0) {
		if ((fd = open(boot, O_RDONLY | O_CLOEXEC)) >= 0 &&
		    fsync(fd) == 0)
			rc = 0;
		else
			warn("fsync %s", boot);
		if (fd >= 0)
			(void)close(fd);
	}
	if (rc != 0) {
		(void)unlink(boot);
		(void)unlink(espkm);
	}
	return (rc);
}

/*
 * The backup disk's xfs, the format step's, mounted in the lay-down's
 * namespace at a new directory mnt, its root open into a->in.backup_fd:
 * provision lays each world's place in it.  0, or -1 said.
 */
static int
backup_mount(struct appliance *a, char *mnt)
{
	if (mkdtemp(mnt) == NULL) {
		warn("mkdtemp %s", mnt);
		return (-1);
	}
	if (mount(a->layout.backup, mnt, "xfs", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL) != 0) {
		warn("mount %s", a->layout.backup);
		(void)rmdir(mnt);
		return (-1);
	}
	if ((a->in.backup_fd = open(mnt, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) < 0) {
		warn("%s", mnt);
		(void)umount2(mnt, UMOUNT_NOFOLLOW);
		(void)rmdir(mnt);
		return (-1);
	}
	return (0);
}

/* The backup disk synced and unmounted: 0, or -1 said. */
static int
backup_umount(struct appliance *a, char *mnt)
{
	int	rc = 0;

	if (syncfs(a->in.backup_fd) != 0) {
		warn("sync %s", a->layout.backup);
		rc = -1;
	}
	(void)close(a->in.backup_fd);
	a->in.backup_fd = -1;
	if (umount2(mnt, UMOUNT_NOFOLLOW) != 0) {
		warn("umount %s", a->layout.backup);
		return (-1);
	}
	(void)rmdir(mnt);
	return (rc);
}

int
appliance_laydown(void *arg)
{
	struct appliance	*a = arg;
	char			 dir[PATH_MAX], boot[PATH_MAX];
	char			 espkm[PATH_MAX];
	char			 bmnt[] = PROVISION_MNT_TEMPLATE;
	uint64_t		 bytes = 0;
	size_t			 i;
	int			 rc = -1, fd, made = 0;

	if (esp_paths(a->esp, dir, boot, espkm) != 0)
		return (-1);
	/*
	 * A mount namespace of the lay-down's own, private all the way down:
	 * the ESP, swmdata and each image mount here and nowhere else.  None
	 * propagates to a host whose / is shared, and one left by an install
	 * killed halfway goes with it.  provision, and the fills it forks,
	 * mount in it: it is the only one they have.
	 */
	if (unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		warn("own mount namespace");
		return (-1);
	}
	/* Every image thin, as large as swmdata: nothing reserved. */
	if ((fd = open(a->layout.swmdata, O_RDONLY | O_CLOEXEC)) < 0 ||
	    ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
		warn("size of %s", a->layout.swmdata);
		if (fd >= 0)
			(void)close(fd);
		return (-1);
	}
	(void)close(fd);
	bytes = bytes / PROVISION_SECTOR_BYTES * PROVISION_SECTOR_BYTES;
	for (i = 0; i < a->in.nimage; i++)
		a->image[i].bytes = bytes;
	if (mkdirs(a->esp, 0755) != 0)
		return (-1);
	if (mount(a->layout.esp, a->esp, "vfat", MS_NOSUID | MS_NODEV |
	    MS_NOEXEC, NULL) != 0) {
		warn("mount %s", a->layout.esp);
		return (-1);
	}
	/*
	 * provision: the blobs, swmdata and its images, keys.wrap last.
	 * Then the keymap and the stub (appliance_esp_boot), last of all,
	 * and removed again on any failure after them, so a failed install
	 * is never booted.
	 */
	if (a->layout.backup != NULL && backup_mount(a, bmnt) != 0) {
		(void)umount2(a->esp, UMOUNT_NOFOLLOW);
		return (-1);
	}
	if (provision(&a->in) == 0 && appliance_esp_boot(a, a->esp) == 0) {
		made = 1;
		rc = 0;
	}
	if (a->layout.backup != NULL && backup_umount(a, bmnt) != 0)
		rc = -1;
	/*
	 * Then every file on the ESP written again, in name order, and every
	 * file and directory given the install's one time: no creation time
	 * groups one world's blobs; then the ESP copied to its twin.
	 */
	if (rc == 0) {
		struct timespec	ts[2];

		ts[0] = ts[1] = a->in.stamp;
		if ((fd = open(a->esp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC)) < 0 || appliance_esp_close(fd, ts, 1) != 0)
			rc = -1;
		if (fd >= 0)
			(void)close(fd);
	}
	if (rc != 0 && made) {
		(void)unlink(boot);
		(void)unlink(espkm);
	}
	if (umount2(a->esp, UMOUNT_NOFOLLOW) != 0) {
		/* Still mounted: the stub goes, the install failed. */
		warn("umount %s", a->esp);
		if (made) {
			(void)unlink(boot);
			(void)unlink(espkm);
		}
		return (-1);
	}
	/* A flush that fails leaves the stub unknown to be there: failed. */
	return (vfat_flush(a->layout.esp) != 0 ? -1 : rc);
}

unsigned long long
appliance_ram(void)
{
	unsigned long long	kb = 0;
	char			line[128];
	FILE			*f;

	if ((f = fopen("/proc/meminfo", "r")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL)
			if (sscanf(line, "MemTotal: %llu kB", &kb) == 1)
				break;
		(void)fclose(f);
	}
	if (kb == 0)
		warnx("machine's RAM is unknown (/proc/meminfo): swap, if "
		    "auto, is least");
	return (kb * 1024);
}

/* Wipe and free the malloc'd string *sp. */
static void
wipe(char **sp)
{
	if (*sp != NULL) {
		size_t	n = strlen(*sp);

		(void)munlock(*sp, n + 1);
		explicit_bzero(*sp, n);
		free(*sp);
		*sp = NULL;
	}
}

void
appliance_free(struct appliance *a)
{
	size_t	i, j;

	for (i = 0; i < KEYS_MAX_SLOTS; i++) {
		wipe(&a->pass[i]);
		wipe(&a->conf[i]);	/* the worlds' layout: not left about */
		wipe(&a->fstab[i]);
		wipe(&a->host[i]);
		wipe(&a->user[i]);
	}
	for (i = 0; i < PROVISION_IMAGES_MAX; i++) {
		free(a->label[i]);
		if (a->fill[i] != NULL) {
			for (j = 0; a->fill[i][j] != NULL; j++)
				free(a->fill[i][j]);
			free(a->fill[i]);
		}
	}
	free(a->disk);
	free(a->esp);
	free(a->layout.esp);
	free(a->layout.swap);
	free(a->layout.swmdata);
	free(a->layout.twin);
	free(a->layout.backup);
	free(a->layout.backup_uuid);
	free(a->media.stub);
	free(a->totp);
	free(a->media.repo);
	free(a->media.kernels);
	free(a->media.image);
	free(a->media.keymaps);
	free(a->keymap);
	free(a->kbd);
	free(a->fw);
	memset(a, 0, sizeof(*a));
}

int
appliance_devs(const char *sys, struct dev_box *b)
{
	if (dev_box_read(sys, NULL, b) != 0)
		return (-1);
	dev_box_facts(sys, NULL, b);
	dev_box_rows_by_id(b);
	return (0);
}

/* The ROM file's enable, sysfs's alone: a test's tree is read as it is. */
static int
rom_enable(int fd, int on)
{
	struct statfs	sf;

	if (fstatfs(fd, &sf) != 0)
		return (-1);
	if (sf.f_type != SYSFS_MAGIC)
		return (0);
	return (pwrite(fd, on ? "1" : "0", 1, 0) == 1 ? 0 : -1);
}

int
appliance_rom_read(const char *sysroot, const char *addr,
    struct gpu_rom_rec *rec)
{
	unsigned long long	 lo, hi, fl;
	uint8_t			*buf;
	char			 rom[PATH_MAX], res[PATH_MAX], line[128];
	FILE			*f;
	uint64_t		 len, off = 0;
	ssize_t			 n;
	int			 fd, i = 0, rc = -1;

	memset(rec, 0, sizeof(*rec));
	if (gpu_rom_id_read(sysroot, addr, &rec->id) != 0 ||
	    snprintf(rom, sizeof(rom), "%s/bus/pci/devices/%s/rom", sysroot,
	    addr) >= (int)sizeof(rom) || snprintf(res, sizeof(res),
	    "%s/bus/pci/devices/%s/resource", sysroot, addr) >=
	    (int)sizeof(res))
		return (-1);
	if (access(rom, F_OK) != 0)
		return (errno == ENOENT ? 1 : -1);
	/* The seventh line of resource, the ROM BAR, as rom_read reads it. */
	if ((f = fopen(res, "re")) == NULL)
		return (-1);
	for (; i < 7 && fgets(line, sizeof(line), f) != NULL; i++)
		;
	(void)fclose(f);
	if (i != 7 || sscanf(line, "%llx %llx %llx", &lo, &hi, &fl) != 3)
		return (-1);
	if (hi == 0 || hi < lo)
		return (1);
	len = hi - lo + 1;
	if (len > GPU_ROM_MAX || (buf = malloc(len)) == NULL)
		return (-1);
	memset(buf, 0xff, len);
	if ((fd = open(rom, O_RDWR | O_CLOEXEC | O_NOFOLLOW)) < 0 &&
	    (fd = open(rom, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		goto out;
	if (rom_enable(fd, 1) == 0) {
		while (off < len && (n = pread(fd, buf + off, len - off,
		    (off_t)off)) > 0)
			off += (uint64_t)n;
		(void)rom_enable(fd, 0);
	}
	(void)close(fd);
	if (off == 0)
		goto out;
	rec->src = lo == 0 || (fl & GPU_ROM_SHADOW) ? GPU_ROM_SRC_BOOT :
	    GPU_ROM_SRC_CARD;
	rec->len = len;
	rec->watched = gpu_rom_walk(buf, len);
	sha256(buf, len, rec->sha);
	rc = 0;
out:
	free(buf);
	return (rc);
}

int
appliance_rom_asked(const struct dev_box *b, size_t g, int nic)
{
	const struct gpu_row	*r;

	if (g >= b->ng || (int)b->g[g].fi == b->disp || !dev_box_usable(b, g))
		return (0);
	if (nic)
		return (1);
	r = b->g[g].row[gpu_path_slot(GPU_VFIO)];
	return (r != NULL && r->state == GPU_ALLOWED);
}

/* The box's device at addr, kept (dev_box_read): its index, or b->ng. */
static size_t
dev_at(const struct dev_box *b, const char *addr)
{
	size_t	g;

	for (g = 0; g < b->ng; g++)
		if (strcmp(b->fn[b->g[g].fi].addr, addr) == 0)
			break;
	return (g);
}

int
appliance_approvals(const struct install_answer *ans, const char *sys,
    const char *kernels, uint64_t now, struct appliance *app)
{
	struct dev_box		 b;
	struct gpu_nic_rec	*n;
	struct gpu_rom_rec	*r;
	const char		*addr;
	uint8_t			 kernel[GPU_ROM_SHA], boxid[GPU_ROM_SHA];
	char			 ids[32], hex[2 * GPU_ROM_SHA + 1];
	size_t			 i, g, j;
	int			 k, rc = -1;

	if (ans->nnic_allow == 0 && ans->nrom_approve == 0)
		return (0);
	if (appliance_devs(sys, &b) != 0) {
		warnx("nic_allow, rom_approve: PCI devices unread");
		return (-1);
	}
	if (ans->nnic_allow > 0 && gpu_box_ident(sys, boxid) != 0) {
		warnx("nic_allow: no box identity");
		goto out;
	}
	if (ans->nnic_allow > 0 && kernels_flavor_sha(kernels, "netvm",
	    kernel) != 0) {
		warnx("nic_allow: no net VM kernel");
		goto out;
	}
	for (i = 0; i < ans->nnic_allow; i++) {
		addr = ans->nic_allow[i].addr;
		n = &app->nicrec[i];
		memset(n, 0, sizeof(*n));
		if ((g = dev_at(&b, addr)) == b.ng ||
		    !dev_box_installable(&b, g) ||
		    gpu_rom_id_read(sys, addr, &n->id) != 0) {
			warnx("nic_allow[%s]: not allowed here", addr);
			goto out;
		}
		(void)snprintf(ids, sizeof(ids), "%04x:%04x:%04x:%04x",
		    n->id.vendor, n->id.device, n->id.subvendor,
		    n->id.subdevice);
		if (strcmp(ids, ans->nic_allow[i].value) != 0) {
			warnx("nic_allow[%s]: %s here", addr, ids);
			goto out;
		}
		n->group = (uint32_t)b.fn[b.g[g].fi].group;
		memcpy(n->kernel, kernel, sizeof(n->kernel));
		memcpy(n->box, boxid, sizeof(n->box));
		n->when = now;
		n->how = GPU_ROM_HOW_INSTALL;
	}
	for (i = 0; i < ans->nrom_approve; i++) {
		addr = ans->rom_approve[i].addr;
		r = &app->rom[i];
		if ((g = dev_at(&b, addr)) == b.ng ||
		    (int)b.g[g].fi == b.disp) {
			warnx("rom_approve[%s]: no such device", addr);
			goto out;
		}
		/* Only what the wizard asks: the release's, or allowed here. */
		for (j = 0; j < ans->nnic_allow &&
		    strcmp(ans->nic_allow[j].addr, addr) != 0; j++)
			;
		if (!appliance_rom_asked(&b, g, j < ans->nnic_allow)) {
			warnx("rom_approve[%s]: not askable", addr);
			goto out;
		}
		if ((k = appliance_rom_read(sys, addr, r)) != 0) {
			warnx("rom_approve[%s]: %s", addr, k > 0 ? "no ROM" :
			    "ROM unread");
			goto out;
		}
		for (j = 0; j < GPU_ROM_SHA; j++)
			(void)snprintf(hex + 2 * j, 3, "%02x", r->sha[j]);
		if (strcmp(hex, ans->rom_approve[i].value) != 0) {
			warnx("rom_approve[%s]: ROM differs", addr);
			goto out;
		}
		r->when = now;
		r->how = GPU_ROM_HOW_INSTALL;
	}
	app->in.nicrec = app->nicrec;
	app->in.nnicrec = ans->nnic_allow;
	app->in.rom = app->rom;
	app->in.nrom = ans->nrom_approve;
	rc = 0;
out:
	dev_box_free(&b);
	return (rc);
}
