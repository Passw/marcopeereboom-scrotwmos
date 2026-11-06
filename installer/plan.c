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
 * plan_compute turns a byol answer and a blank disk into the ordered list
 * of steps that installs a bootable Void with scrotwm: partition the
 * disk, fill the root (swmtool fill byol: the base, the kernel and GRUB,
 * the userland, scrotwmos), write fstab, install GRUB and give the
 * machine its identity.  The layout is the future-proof one -- an ESP
 * and one root, /boot inside the root.  Computing
 * is pure and touches no disk; only plan_execute (elsewhere) runs it.
 */

#include "installer/appliance.h"	/* APPLIANCE_SESSION_UID, _SHARE_GID */
#include "lib/libsession/session.h"	/* SESSION_ROOTS_ROOT, _SHARE_ROOT */

#include <sys/mman.h>

#include <ctype.h>
#include <err.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *
xasprintf(const char *fmt, ...)
{
	char	*s;
	va_list	 ap;

	va_start(ap, fmt);
	if (vasprintf(&s, fmt, ap) == -1)
		err(1, "vasprintf");
	va_end(ap);
	return (s);
}

static struct step *
plan_push(struct plan *p)
{
	struct step	*s;

	if (p->n == p->cap) {
		size_t	 ncap = p->cap ? p->cap * 2 : 16;
		void	*np = realloc(p->step, ncap * sizeof(*p->step));

		if (np == NULL)
			err(1, "realloc");
		p->step = np;
		p->cap = ncap;
	}
	s = &p->step[p->n++];
	memset(s, 0, sizeof(*s));
	return (s);
}

/*
 * A command step: desc, optional stdin, then a NULL-terminated argv.
 * Every argv string is copied, so the caller keeps ownership of what it
 * passes and frees its own temporaries.
 */
static void
step_cmd(struct plan *p, const char *desc, const char *input, ...)
{
	struct step	*s = plan_push(p);
	va_list		 ap;
	size_t		 argc = 0, i;
	const char	*a;

	va_start(ap, input);
	while ((a = va_arg(ap, const char *)) != NULL)
		argc++;
	va_end(ap);

	s->kind = STEP_CMD;
	s->desc = xstrdup(desc);
	s->input = input != NULL ? xstrdup(input) : NULL;
	s->argv = calloc(argc + 1, sizeof(*s->argv));
	if (s->argv == NULL)
		err(1, "calloc");

	va_start(ap, input);
	for (i = 0; i < argc; i++)
		s->argv[i] = xstrdup(va_arg(ap, const char *));
	va_end(ap);
}

/* A file-write step.  It takes ownership of the path and content. */
static void
step_write(struct plan *p, const char *desc, char *path, char *content,
    unsigned int mode)
{
	struct step	*s = plan_push(p);

	s->kind = STEP_WRITE;
	s->desc = xstrdup(desc);
	s->path = path;
	s->content = content;
	s->mode = mode;
}

/*
 * Mark the last-added step as carrying a secret on its stdin: its stored
 * copy is wiped at point-of-use (plan_execute) with a plan_free backstop,
 * and it is mlock'd here so it cannot page to swap during the -- possibly
 * long -- window before it is consumed.
 */
static void
step_mark_secret(struct plan *p)
{
	struct step	*s = &p->step[p->n - 1];

	s->secret = 1;
	if (s->input != NULL)
		(void)mlock(s->input, strlen(s->input) + 1);	/* best effort */
}

void
plan_byol_paths(const struct install_session *s, char *root, char *home,
    size_t cap)
{
	if (strcmp(s->kind, "vm") == 0) {
		(void)snprintf(root, cap, INSTALL_BYOL_DATA "/vm/%s.img",
		    s->name);
		home[0] = '\0';
	} else {
		(void)snprintf(root, cap, SESSION_ROOTS_ROOT "/%s", s->name);
		(void)snprintf(home, cap, INSTALL_BYOL_DATA "/home/%s",
		    s->name);
	}
}

/*
 * byol's sessions laid under target, as a dom0's world session is
 * (appliance_worlds): each root filled by swmtool fill root from repo and
 * own, the worlds' repo, which brings the agent -- a container's a
 * directory, a VM's an xfs on a thin disk file, filled mounted at
 * target/mnt, then given to its uid, which opens it; a container's home
 * from skel; the share when a session is in it.  uid by place, as a
 * world's sessions are.
 */
static void
plan_byol_sessions(const struct install_answer *ans, const char *target,
    const char *tool, const char *own, const char *kernels, struct plan *p)
{
	const struct install_session	*s;
	char				 root[PATH_MAX], home[PATH_MAX];
	char				*at, *hat, *mnt, *vms, *uid, *ugid;
	char				*desc, *share;
	size_t				 i;
	int				 vm, shared = 0;

	mnt = xasprintf("%s/mnt", target);
	vms = xasprintf("%s" INSTALL_BYOL_DATA "/vm", target);
	for (i = 0; i < ans->nsession; i++)
		if (strcmp(ans->session[i].kind, "vm") == 0) {
			step_cmd(p, "make the VM disks' directory", NULL,
			    "mkdir", "-p", vms, (char *)NULL);
			step_cmd(p, "make the mount point", NULL, "mkdir", "-p",
			    mnt, (char *)NULL);
			break;
		}
	for (i = 0; i < ans->nsession; i++) {
		s = &ans->session[i];
		vm = strcmp(s->kind, "vm") == 0;
		plan_byol_paths(s, root, home, sizeof(root));
		at = xasprintf("%s%s", target, root);
		uid = xasprintf("%zu", APPLIANCE_SESSION_UID + i);
		ugid = xasprintf("%s:%s", uid, uid);
		desc = xasprintf("make %s's %s", s->name, vm ? "disk (thin)" :
		    "root");
		if (vm) {
			step_cmd(p, desc, NULL, "truncate", "-s",
			    INSTALL_BYOL_DISK, at, (char *)NULL);
			step_cmd(p, "format it (xfs)", NULL, "mkfs.xfs", "-q",
			    at, (char *)NULL);
			step_cmd(p, "mount it", NULL, "mount", "-o", "loop", at,
			    mnt, (char *)NULL);
		} else
			step_cmd(p, desc, NULL, "mkdir", "-p", at,
			    (char *)NULL);
		free(desc);
		desc = xasprintf("fill %s's root (swmtool fill root)", s->name);
		step_cmd(p, desc, NULL, tool, "fill", "root", ans->repo, own,
		    kernels, s->name, s->packages, s->apps, vm ? "nohome" :
		    "home", vm ? mnt : at, (char *)NULL);
		free(desc);
		if (vm) {
			step_cmd(p, "unmount it", NULL, "umount", mnt,
			    (char *)NULL);
			p->step[p->n - 1].retries = 10;
			desc = xasprintf("give %s's disk to its uid", s->name);
			step_cmd(p, desc, NULL, "chown", ugid, at,
			    (char *)NULL);
			free(desc);
			step_cmd(p, "and to it alone", NULL, "chmod", "0600", at,
			    (char *)NULL);
		} else {
			hat = xasprintf("%s%s", target, home);
			desc = xasprintf("make %s's home", s->name);
			step_cmd(p, desc, NULL, "mkdir", "-p", hat,
			    (char *)NULL);
			free(desc);
			desc = xasprintf("fill %s's home (swmtool fill home)",
			    s->name);
			step_cmd(p, desc, NULL, tool, "fill", "home", uid, hat,
			    (char *)NULL);
			free(desc);
			free(hat);
		}
		shared |= strcmp(s->share, "yes") == 0;
		free(at);
		free(uid);
		free(ugid);
	}
	if (shared) {
		share = xasprintf("%s" SESSION_SHARE_ROOT, target);
		uid = xasprintf("%d", APPLIANCE_SHARE_GID);
		step_cmd(p, "make the share", NULL, "mkdir", "-p", share,
		    (char *)NULL);
		step_cmd(p, "fill the share (swmtool fill share)", NULL, tool,
		    "fill", "share", uid, share, (char *)NULL);
		free(share);
		free(uid);
	}
	free(mnt);
	free(vms);
}

char *
part_name(const char *disk, int n)
{
	size_t	len = strlen(disk);
	int	digit = len > 0 && isdigit((unsigned char)disk[len - 1]);

	return (xasprintf("%s%s%d", disk, digit ? "p" : "", n));
}

int
plan_compute(const struct install_answer *ans, const char *disk,
    const char *target, const char *tool, const char *rel, const char *conf,
    const char *passphrase, const char *luks_uuid, struct plan *p)
{
	char		*tree = xasprintf("%s/" APPLIANCE_BYOL_NAME, rel);
	char		*own = xasprintf("%s/" APPLIANCE_REPO_NAME, rel);
	char		*kernels = xasprintf("%s/" APPLIANCE_KERNELS_NAME, rel);
	char		*esp = part_name(disk, 1);
	char		*root = part_name(disk, 2);
	char		*efidir = xasprintf("%s/boot/efi", target);
	char		*devdir = xasprintf("%s/dev", target);
	char		*procdir = xasprintf("%s/proc", target);
	char		*sysdir = xasprintf("%s/sys", target);
	char		*resolv = xasprintf("%s/etc/resolv.conf", target);
	char		*xbpsd = xasprintf("%s/etc/xbps.d", target);
	char		*bootx64 = xasprintf("%s/boot/efi/EFI/BOOT/BOOTX64.EFI",
			    target);
	char		*zone = xasprintf("/usr/share/zoneinfo/%s", ans->timezone);
	char		*creds;
	/*
	 * Encryption (at-rest FDE): the root partition becomes a LUKS2
	 * container, and everything downstream -- mkfs, mount, fstab, GRUB --
	 * refers to the opened mapper, not the raw partition.  The ESP stays
	 * plaintext (firmware must read it).  GRUB reads /boot from inside the
	 * container via cryptomount; dracut unlocks it again for the kernel.
	 * passphrase == NULL leaves everything plaintext.
	 */
	int		 encrypt = passphrase != NULL;
	/*
	 * The mapper's name: the installed box's (crypttab), and the
	 * install's own, its partition's, so installs to two disks at once
	 * never meet and a re-run to one closes what it left.
	 */
	const char	*bootname = "swmroot", *leaf = strrchr(root, '/');
	char		*mapname = xasprintf("%s-%s", bootname, leaf != NULL ?
			    leaf + 1 : root);
	char		*rootdev = encrypt ?
	    xasprintf("/dev/mapper/%s", mapname) : xstrdup(root);

	memset(p, 0, sizeof(*p));

	/*
	 * The disk: a GPT with an ESP and one root, /boot on the root.
	 * sfdisk reads this layout on stdin (sgdisk/parted are not on the
	 * box); the ESP is a fixed 512 MiB and root takes the rest.
	 */
	step_cmd(p, "partition the disk (GPT: ESP + root)",
	    "label: gpt\n"
	    "size=512MiB, type=uefi, name=\"EFI System\"\n"
	    "type=linux, name=\"" INSTALL_LABEL_ROOT "\"\n",
	    "sfdisk", disk, (char *)NULL);

	/*
	 * sfdisk re-reads the partition table (BLKRRPART), but the /dev nodes for
	 * the new partitions are created asynchronously by udev -- the next step
	 * (mkfs on esp/root) races that and fails "unable to open <part>: No such
	 * file or directory" on a busy box where udev lags.  Wait for BOTH nodes
	 * to appear (settling udev each poll) before anyone touches them.  $1/$2
	 * are the partition paths; up to ~10s, then fail loudly.
	 */
	step_cmd(p, "wait for the partition nodes", NULL,
	    "sh", "-c",
	    "_i=0; while [ $_i -lt 50 ]; do "
	    "[ -b \"$1\" ] && [ -b \"$2\" ] && exit 0; "
	    "udevadm settle 2>/dev/null; sleep 0.2; _i=$((_i+1)); done; "
	    "echo \"partition nodes $1/$2 never appeared\" >&2; exit 1",
	    "sh", esp, root, (char *)NULL);

	step_cmd(p, "format the ESP (vfat)", NULL,
	    "mkfs.vfat", "-F", "32", "-n", INSTALL_LABEL_ESP, esp,
	    (char *)NULL);

	/*
	 * Encrypt the root partition, if asked.  LUKS2 with a pbkdf2 keyslot
	 * (GRUB 2.12 cannot derive argon2), a pinned UUID so fstab/crypttab/
	 * the kernel cmdline can name it without depending on a produced
	 * value, and the passphrase fed on stdin (never argv, so it never
	 * shows in the plan).  Then open it; the mapper is what gets a
	 * filesystem.
	 */
	if (encrypt) {
		/*
		 * Tear down any mapper left open by a previous, half-finished
		 * run so a re-run is idempotent; harmless (ignored) when none
		 * is active.
		 */
		step_cmd(p, "close any stale mapper (idempotent)", NULL,
		    "cryptsetup", "close", mapname, (char *)NULL);
		p->step[p->n - 1].ignore_fail = 1;

		/*
		 * pbkdf2 (GRUB 2.12 cannot argon2); a pinned UUID; cipher and
		 * key size pinned for auditability and to survive a defaults
		 * change; a raised iter-time so a fast build box does not bake a
		 * weak iteration count into the header.  The passphrase is on
		 * stdin (never argv), and the step is marked secret so its
		 * stored copy is wiped when the plan is freed.
		 */
		step_cmd(p, "encrypt the root (LUKS2, pbkdf2 for GRUB)",
		    passphrase,
		    "cryptsetup", "luksFormat", "--type", "luks2",
		    "--pbkdf", "pbkdf2", "--iter-time", "5000",
		    "--cipher", "aes-xts-plain64", "--key-size", "512",
		    "--uuid", luks_uuid, "--batch-mode", root, (char *)NULL);
		step_mark_secret(p);
		step_cmd(p, "open the encrypted root", passphrase,
		    "cryptsetup", "open", "--type", "luks2", root, mapname,
		    (char *)NULL);
		step_mark_secret(p);
	}
	/*
	 * GRUB reads /boot from this root, so the xfs must use only
	 * features GRUB understands.  mkfs.xfs turns on newer incompat
	 * superblock features by default (exchange-range, parent
	 * pointers, 64-bit extent counters); GRUB 2.12 rejects an xfs
	 * that carries them with "unsupported incompatible features" and
	 * grub-install fails with "unknown filesystem".  Turn those three
	 * off; what remains (ftype, sparse inodes, bigtime, and the
	 * read-only-compat finobt/rmapbt/reflink) GRUB reads.  This is the
	 * same fs GRUB will read from inside the LUKS root later.
	 */
	step_cmd(p, "format the root (xfs, GRUB-readable feature set)", NULL,
	    "mkfs.xfs", "-q", "-f", "-i", "exchange=0,nrext64=0",
	    "-n", "parent=0", "-L", INSTALL_LABEL_ROOT, rootdev,
	    (char *)NULL);

	step_cmd(p, "mount the root", NULL,
	    "mount", rootdev, target, (char *)NULL);
	step_cmd(p, "make the ESP mountpoint", NULL,
	    "mkdir", "-p", efidir, (char *)NULL);
	step_cmd(p, "mount the ESP", NULL,
	    "mount", esp, efidir, (char *)NULL);

	/*
	 * The KERNEL SERIES: Void's `linux` metapackage tracks the LTS series
	 * (currently linux6.18), but byol runs the 7.2 series, as the guest
	 * blob and the dev box do.  So ignore `linux` and `linux6.18`; the
	 * fill installs `linux7.2` by name, and the target stays on 7.2 for
	 * later xbps-install too.  byol is a normal Void on its machine: its
	 * firmware comes with base-system.
	 */
	step_cmd(p, "make the target xbps.d dir", NULL,
	    "mkdir", "-p", xbpsd, (char *)NULL);
	step_write(p, "pin the kernel series to 7.2",
	    xasprintf("%s/etc/xbps.d/00-kernel-7.2.conf", target),
	    xstrdup(
	    "# generated by swmtool install -- the kernel pinned to 7.2\n"
	    "ignorepkg=linux\n"
	    "ignorepkg=linux6.18\n"), 0644);

	/*
	 * The root, filled as a world root is (swmtool fill): the Void base,
	 * the kernel and GRUB, the session essentials, the rescue set, the
	 * answer's sets and the compositor's runtime from the repo; then in
	 * C the scrotwmos tree, the compositor's config and service, the
	 * network, and the serial console's getty.  The user, the keyboard
	 * and the console are words the answer checked; with no console the
	 * argv ends before it.
	 */
	step_cmd(p, "fill the root (swmtool fill byol)", NULL,
	    tool, "fill", "byol", ans->repo, ans->packages, ans->user,
	    ans->keyboard, tree, target, ans->serial_console, (char *)NULL);
	step_write(p, "write the compositor's config, its sessions'",
	    xasprintf("%s/etc/scrotwmos/swm-wl.conf", target), xstrdup(conf),
	    0644);
	plan_byol_sessions(ans, target, tool, own, kernels, p);

	/* The chroot needs the kernel interfaces bound in. */
	step_cmd(p, "bind /dev into the target", NULL,
	    "mount", "--rbind", "/dev", devdir, (char *)NULL);
	step_cmd(p, "bind /proc into the target", NULL,
	    "mount", "--rbind", "/proc", procdir, (char *)NULL);
	step_cmd(p, "bind /sys into the target", NULL,
	    "mount", "--rbind", "/sys", sysdir, (char *)NULL);
	/*
	 * DNS for the chroot -- only an ONLINE install (ans->repo a URL) needs
	 * it.  An offline install from a bundled local repo has no resolv.conf
	 * in the installer environment and needs none, so a missing source is
	 * not fatal.
	 */
	step_cmd(p, "carry resolv.conf in for the chroot's network", NULL,
	    "cp", "/etc/resolv.conf", resolv, (char *)NULL);
	p->step[p->n - 1].ignore_fail = 1;

	/*
	 * fstab and the bootloader reference the filesystem labels, not
	 * UUIDs, so nothing here depends on a value a command produced.
	 */
	step_write(p, "write fstab (by label)",
	    xasprintf("%s/etc/fstab", target),
	    xstrdup("# /etc/fstab -- generated by swmtool install\n"
	    "LABEL=" INSTALL_LABEL_ROOT "  /          xfs   defaults"
	    "          0 1\n"
	    "LABEL=" INSTALL_LABEL_ESP "        /boot/efi  vfat  "
	    "defaults,noatime  0 2\n"),
	    0644);
	step_write(p, "write the hostname",
	    xasprintf("%s/etc/hostname", target),
	    xasprintf("%s\n", ans->hostname), 0644);

	/*
	 * A controlled /etc/default/grub, so grub-mkconfig produces a
	 * deterministic grub.cfg (reproducibility) and, when the answer
	 * asks for it, a serial console -- kept alongside tty0 so real
	 * glass still works, and mirrored to the GRUB menu for a headless
	 * box when GRUB has a unit for the port (a ttyS<n>), at its speed.
	 * Written before grub-mkconfig so it is picked up.
	 */
	{
		struct serial_console	 c;
		const char		*sc = ans->serial_console;
		int			 grub_serial = sc != NULL &&
		    answer_serial(sc, &c) == 0 && c.unit[0] != '\0';
		const char		*term = grub_serial ?
		    "serial console" : "console";
		char			*cons = sc != NULL ?
		    xasprintf(" console=tty0 console=%s", sc) : xstrdup("");
		char			*scmd = grub_serial ? xasprintf(
		    "GRUB_SERIAL_COMMAND=\"serial --unit=%s --speed=%s\"\n",
		    c.unit, c.speed) : xstrdup("");
		/*
		 * When encrypting: GRUB must unlock the root to read /boot, so
		 * enable cryptodisk (grub-install then embeds the cryptomount
		 * preamble); and the kernel's dracut must re-unlock it, so name
		 * the container by its pinned UUID on the cmdline.
		 */
		char		*cryptline = encrypt ?
		    xstrdup("GRUB_ENABLE_CRYPTODISK=y\n") : xstrdup("");
		char		*rdluks = encrypt ?
		    xasprintf(" rd.luks.uuid=%s", luks_uuid) : xstrdup("");

		step_write(p, "write /etc/default/grub",
		    xasprintf("%s/etc/default/grub", target),
		    xasprintf(
		    "# /etc/default/grub -- generated by swmtool install\n"
		    "GRUB_DEFAULT=0\n"
		    "GRUB_TIMEOUT=2\n"
		    "GRUB_DISTRIBUTOR=\"scrotwmos\"\n"
		    "GRUB_CMDLINE_LINUX_DEFAULT=\"loglevel=4%s\"\n"
		    "GRUB_CMDLINE_LINUX=\"%s\"\n"
		    "GRUB_TERMINAL_INPUT=\"%s\"\n"
		    "GRUB_TERMINAL_OUTPUT=\"%s\"\n"
		    "%s%s", cons, rdluks, term, term, cryptline, scmd), 0644);
		free(cons);
		free(scmd);
		free(cryptline);
		free(rdluks);
	}

	/*
	 * The crypt plumbing the kernel side needs: crypttab names the mapper
	 * by the pinned LUKS UUID, and a dracut drop-in forces the crypt
	 * module into the initramfs (host-only detection in a chroot would see
	 * the build host, not the target, so make it explicit).
	 */
	if (encrypt) {
		step_write(p, "write /etc/crypttab",
		    xasprintf("%s/etc/crypttab", target),
		    xasprintf("# /etc/crypttab -- generated by swmtool install\n"
		    "%s  UUID=%s  none  luks\n", bootname, luks_uuid), 0644);
		step_write(p, "force the dracut crypt module",
		    xasprintf("%s/etc/dracut.conf.d/10-swm-crypt.conf", target),
		    xstrdup("# generated by swmtool install\n"
		    "add_dracutmodules+=\" crypt dm rootfs-block \"\n"), 0644);
	}

	step_cmd(p, "install GRUB to the ESP", NULL,
	    "chroot", target, "grub-install", "--target=x86_64-efi",
	    "--efi-directory=/boot/efi", "--bootloader-id=Void",
	    "--removable", (char *)NULL);
	/*
	 * Anti-brick: grub-install exiting 0 does not guarantee the removable
	 * boot file landed.  A UEFI box with empty NVRAM boots ONLY
	 * \EFI\BOOT\BOOTX64.EFI (the removable fallback), so assert it exists
	 * before we ever reboot -- a failure here halts the installer (never
	 * reboots) instead of leaving an unbootable disk.  The ESP is still
	 * mounted at target/boot/efi at this point.
	 */
	step_cmd(p, "verify the removable EFI boot file exists (anti-brick)",
	    NULL, "test", "-f", bootx64, (char *)NULL);
	step_cmd(p, "generate grub.cfg", NULL,
	    "chroot", target, "grub-mkconfig", "-o", "/boot/grub/grub.cfg",
	    (char *)NULL);
	step_cmd(p, "reconfigure the base (kernel, initramfs)", NULL,
	    "chroot", target, "xbps-reconfigure", "-fa", (char *)NULL);

	step_cmd(p, "set the timezone", NULL,
	    "chroot", target, "ln", "-sf", zone, "/etc/localtime",
	    (char *)NULL);

	/*
	 * Identity.  byol is a normal OS with a login account: the kvm group
	 * and the login user, its shell bash as a session's
	 * (SESSION_DEFAULT_SHELL), its crypt(3) hash set.  wheel is root's,
	 * by the fill's sudoers.d/wheel.  Not video: card* stays root's,
	 * behind the seat; a card with no render node draws with pixman.
	 */
	step_cmd(p, "create the kvm group", NULL,
	    "chroot", target, "groupadd", "-f", "kvm", (char *)NULL);
	step_cmd(p, "create the login user", NULL,
	    "chroot", target, "useradd", "-m", "-G", "kvm,wheel",
	    "-s", "/bin/bash", ans->user, (char *)NULL);
	/*
	 * Set the password from its crypt(3) hash via chpasswd on stdin, not
	 * usermod -p on argv: a hash is a secret (offline-crackable), so it
	 * must not sit in the process arguments (visible in ps and in the dry
	 * run).  The step is marked secret so its stored copy is wiped the
	 * instant chpasswd has consumed it.
	 */
	creds = xasprintf("%s:%s\n", ans->user, ans->password_hash);
	step_cmd(p, "set the login password (hash, off argv)", creds,
	    "chroot", target, "chpasswd", "--encrypted", (char *)NULL);
	step_mark_secret(p);
	explicit_bzero(creds, strlen(creds));	/* step_cmd copied it */
	free(creds);

	/*
	 * Record exactly which packages this install resolved to, so the
	 * tree it produced is auditable and replayable -- the base repo
	 * floats, so the answer file alone does not pin the output.  The
	 * manifest lands in the config dir the fill made.
	 */
	step_cmd(p, "record the package manifest", NULL,
	    "chroot", target, "xbps-query", "-l", (char *)NULL);
	p->step[p->n - 1].outpath =
	    xasprintf("%s/etc/scrotwmos/install-manifest.txt", target);

	/*
	 * The last chroot step (the manifest) may still be releasing the
	 * tree when this runs; retry the unmount a few times against that
	 * transient EBUSY rather than fail the whole install.
	 */
	step_cmd(p, "unmount the target", NULL,
	    "umount", "-R", target, (char *)NULL);
	p->step[p->n - 1].retries = 10;

	/* Close the LUKS mapper so the loop/disk is free for the caller. */
	if (encrypt) {
		step_cmd(p, "close the encrypted root", NULL,
		    "cryptsetup", "close", mapname, (char *)NULL);
		p->step[p->n - 1].retries = 10;
	}

	free(tree);
	free(own);
	free(kernels);
	free(esp);
	free(root);
	free(mapname);
	free(rootdev);
	free(efidir);
	free(devdir);
	free(procdir);
	free(sysdir);
	free(resolv);
	free(xbpsd);
	free(bootx64);
	free(zone);
	return (0);
}

/*
 * The appliance's two scripts, embedded (sh -c: no file to change under
 * us), each one command, run with PATH their whole environment.  The GPT
 * -- the ESP from 1 MiB, swap when there is some, swmdata the rest -- each
 * start and size given in the disk's own sectors, bare, so sfdisk places
 * them exactly there and aligns nothing to a grain of its own (the
 * layout, which appliance_parts proves, is the one authority); every old
 * partition start wiped, udev let settle, the new nodes waited for:
 *   <disk> <esp-mib> <swap-mib> <esp> <swap|-> <swmdata>
 */
static const char	part_script[] =
	"set -eu\n"
	"disk=$1 esp_mib=$2 swap_mib=$3 esp=$4 swap=$5 swmdata=$6\n"
	"m=$((1048576 / $(blockdev --getss \"$disk\")))\n"
	"swap_at=$((m + esp_mib * m))\n"
	"data_at=$((swap_at + swap_mib * m))\n"
	"{\n"
	"\tprintf 'label: gpt\\n'\n"
	"\tprintf 'start=%s, size=%s, type=uefi, name=\"EFI System\"\\n' "
	"\"$m\" \"$((esp_mib * m))\"\n"
	"\t[ \"$swap_mib\" -eq 0 ] ||\n"
	"\t    printf 'start=%s, size=%s, type=swap, name=\"swap\"\\n' "
	"\"$swap_at\" \"$((swap_mib * m))\"\n"
	"\tprintf 'start=%s, type=linux, "
	"name=\"" INSTALL_LABEL_SWMDATA "\"\\n' "
	"\"$data_at\"\n"
	"} | sfdisk --quiet --wipe always --wipe-partitions always \"$disk\"\n"
	"udevadm settle 2>/dev/null || :\n"
	"_i=0\n"
	"until [ -b \"$esp\" ] && [ -b \"$swmdata\" ] &&\n"
	"    { [ \"$swap\" = - ] || [ -b \"$swap\" ]; }; do\n"
	"\t[ $_i -lt 50 ] || { echo \"the partitions never appeared\" >&2; "
	"exit 1; }\n"
	"\tsleep 0.2\n"
	"\t_i=$((_i + 1))\n"
	"done\n";

/*
 * The ESP made vfat, and the swap named filled with ciphertext under a key
 * read from /dev/urandom and never kept (the key size is what is read), so
 * what is used and what is not look alike.  "-" fills nothing: there is no
 * swap, or it is left as it was (swap_fill = no).  After the fill udev is
 * let settle, which may still hold the mapping (a settle that fails or
 * times out is no reason to stop), and the mapping is closed; one
 * cryptsetup still knows after that is closed once more and stops the
 * step, and so the install.  Until that close, a failure -- the close's
 * own included -- settles and closes it (the EXIT trap):
 *   <esp> <swap to fill|->
 */
static const char	format_script[] =
	"set -eu\n"
	"esp=$1 swap=$2\n"
	"mkfs.vfat -F 32 -n " INSTALL_LABEL_ESP " \"$esp\" >/dev/null\n"
	"[ \"$swap\" = - ] && exit 0\n"
	"m=swmfill-$$\n"
	"trap 'exit 1' HUP INT TERM\n"
	"trap 'udevadm settle || :; cryptsetup close \"$m\"' EXIT\n"
	"cryptsetup open --type plain --cipher aes-xts-plain64 --key-size 512 "
	"--key-file /dev/urandom \"$swap\" \"$m\"\n"
	"blkdiscard -z \"/dev/mapper/$m\"\n"
	"udevadm settle || :\n"
	"cryptsetup close \"$m\"\n"
	"trap - EXIT\n"
	"if cryptsetup status \"$m\" >/dev/null 2>&1; then\n"
	"\tcryptsetup close \"$m\" || :\n"
	"\techo \"the swap's mapping $m is still there after its close\" >&2\n"
	"\texit 1\n"
	"fi\n";

int
plan_appliance(const char *disk, const struct appliance_disk *d,
    const struct appliance_calls *c, struct plan *p)
{
	char		*mib = xasprintf("%lu", d->esp_mib);
	char		*smib = xasprintf("%lu", d->swap_mib);
	const char	*swap = d->swap != NULL ? d->swap : "-";
	const char	*fill = d->swap != NULL && d->swap_fill ? d->swap : "-";
	char		*fdesc;
	struct step	*s;

	memset(p, 0, sizeof(*p));
	s = plan_push(p);
	s->kind = STEP_CALL;
	s->desc = xstrdup("Erasing the old boot partition");
	s->call = c->shred;
	s->arg = c->arg;

	step_cmd(p, d->swap != NULL ? "Partitioning the disk: boot, swap and "
	    "data" : "Partitioning the disk: boot and data", NULL, "sh", "-c",
	    part_script, "parts",
	    disk, mib, smib, d->esp, swap, d->swmdata, (char *)NULL);
	p->step[p->n - 1].clean = 1;

	s = plan_push(p);
	s->kind = STEP_CALL;
	s->desc = xstrdup("Checking the new partitions");
	s->call = c->parts;
	s->arg = c->arg;

	if (d->swap == NULL)
		fdesc = xstrdup("Formatting the boot partition");
	else
		fdesc = xasprintf("Formatting the boot partition and %lu "
		    "MiB of swap%s", d->swap_mib, d->swap_fill ?
		    ", filled with random data" : "");
	step_cmd(p, fdesc, NULL, "sh", "-c", format_script, "format",
	    d->esp, fill, (char *)NULL);
	p->step[p->n - 1].clean = 1;
	free(fdesc);

	/* The rest is one call, in C: the worlds, keys.wrap, the stub last. */
	s = plan_push(p);
	s->kind = STEP_CALL;
	s->desc = xstrdup(c->what);
	s->call = c->laydown;
	s->arg = c->arg;

	free(mib);
	free(smib);
	return (0);
}

void
plan_render(const struct plan *p, FILE *out)
{
	size_t	 i, j;

	for (i = 0; i < p->n; i++) {
		const struct step	*s = &p->step[i];

		fprintf(out, "%2zu. %s\n", i + 1, s->desc);
		if (s->kind == STEP_CMD) {
			fprintf(out, "      $");
			for (j = 0; s->argv[j] != NULL; j++)
				fprintf(out, " %s", s->argv[j]);
			if (s->outpath != NULL)
				fprintf(out, " > %s", s->outpath);
			fprintf(out, "\n");
			if (s->input != NULL)
				fprintf(out, "      (stdin: %s)\n",
				    s->secret ? "secret" : "data");
		} else if (s->kind == STEP_WRITE) {
			fprintf(out, "      > %s (mode %04o, %zu bytes)\n",
			    s->path, s->mode, strlen(s->content));
		} else
			fprintf(out, "      (in this process)\n");
	}
}

void
plan_free(struct plan *p)
{
	size_t	 i, j;

	for (i = 0; i < p->n; i++) {
		struct step	*s = &p->step[i];

		free(s->desc);
		/*
		 * A secret input is normally wiped the instant its step runs;
		 * this is the backstop for a plan built but never executed (a
		 * dry run) so a passphrase copy is never freed in the clear.
		 */
		if (s->input != NULL) {
			if (s->secret) {
				size_t	n = strlen(s->input);

				(void)munlock(s->input, n + 1);
				explicit_bzero(s->input, n);
			}
			free(s->input);
		}
		free(s->outpath);
		free(s->path);
		free(s->content);
		if (s->argv != NULL) {
			for (j = 0; s->argv[j] != NULL; j++)
				free(s->argv[j]);
			free(s->argv);
		}
	}
	free(p->step);
	memset(p, 0, sizeof(*p));
}
