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
 * disk, encrypt the root, fill it (swmtool fill byol: the base, the
 * kernel, the userland, scrotwmos), write fstab, lay byol's boot stub and
 * its keys and give the machine its identity.  The layout is the
 * future-proof one -- an ESP and one LUKS root, /boot inside it.  Computing
 * is pure and touches no disk; only plan_execute (elsewhere) runs it.
 */

#include "installer/appliance.h"	/* APPLIANCE_SESSION_UID, _SHARE_GID */
#include "lib/libkeys/keys.h"		/* KEYS_ROOTKEY_PATH, _BYOL_DIR */
#include "lib/libsession/session.h"	/* SESSION_ROOTS_ROOT, _SHARE_ROOT */
#include "lib/libsession/mon_points.h"	/* POINTS_STORE_DIR */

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

/* The most arguments a step_cmd takes. */
#define STEP_ARGV_MAX	64

/*
 * A command step: desc, optional stdin, then a NULL-terminated argv,
 * an array (step_cmdv) or the arguments themselves (step_cmd).  Every
 * argv string is copied, so the caller keeps ownership of what it
 * passes and frees its own temporaries.
 */
static void
step_cmdv(struct plan *p, const char *desc, const char *input,
    const char *const argv[])
{
	struct step	*s = plan_push(p);
	size_t		 argc = 0, i;

	while (argv[argc] != NULL)
		argc++;
	s->kind = STEP_CMD;
	s->desc = xstrdup(desc);
	s->input = input != NULL ? xstrdup(input) : NULL;
	s->argv = calloc(argc + 1, sizeof(*s->argv));
	if (s->argv == NULL)
		err(1, "calloc");
	for (i = 0; i < argc; i++)
		s->argv[i] = xstrdup(argv[i]);
}

static void
step_cmd(struct plan *p, const char *desc, const char *input, ...)
{
	const char	*argv[STEP_ARGV_MAX + 1];
	va_list		 ap;
	size_t		 argc = 0;

	va_start(ap, input);
	while ((argv[argc] = va_arg(ap, const char *)) != NULL)
		if (++argc == STEP_ARGV_MAX)
			errx(1, "step %s: more than %d arguments", desc,
			    STEP_ARGV_MAX);
	va_end(ap);
	step_cmdv(p, desc, input, argv);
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
 * Mark the last-added step as carrying a secret on its stdin or in the
 * file it writes: its stored copy is wiped at point-of-use (plan_execute)
 * with a plan_free backstop, and it is mlock'd here so it cannot page to
 * swap during the -- possibly long -- window before it is consumed.
 */
static void
step_mark_secret(struct plan *p)
{
	struct step	*s = &p->step[p->n - 1];

	s->secret = 1;
	if (s->input != NULL)
		(void)mlock(s->input, strlen(s->input) + 1);	/* best effort */
	if (s->content != NULL)
		(void)mlock(s->content, strlen(s->content) + 1);
}

void
plan_byol_disk(const char *name, char *disk, size_t cap)
{
	(void)snprintf(disk, cap, INSTALL_BYOL_DATA "/vm/%s.img", name);
}

void
plan_byol_paths(const struct install_session *s, char *root, char *home,
    size_t cap)
{
	if (strcmp(s->kind, "vm") == 0) {
		plan_byol_disk(s->name, root, cap);
		home[0] = '\0';
	} else {
		(void)snprintf(root, cap, SESSION_ROOTS_ROOT "/%s", s->name);
		(void)snprintf(home, cap, INSTALL_BYOL_DATA "/home/%s",
		    s->name);
	}
}

/*
 * Encrypted, byol's boot is its stub (bin/swmstub/byolstub.c): at the
 * ESP's removable path, and beside it in \EFI\scrotwmos each kernel and
 * its initramfs, the command line, and the list the stub reads, the
 * newest first.  The user's login boots the newest; rescue picks one.
 * The hook runs on a kernel's install and, by a link of the same name in
 * post-remove, its removal (a removal names its kernel, or is refused).
 * An ESP that is not mounted is refused: the files would land in the
 * root's empty /boot/efi.  The ESP is made from the root, never trusted:
 * the root's newest PLAN_PREBOOT_KEEP kernels (/boot/vmlinuz-<v>) are
 * listed, each made again (its kernel copied, its initrd by dracut) when
 * its ESP files are not the sums the hook took when it made them
 * (INSTALL_BYOL_ESP_SUMS), each one named always; then the command line
 * and the stub; every other version directory goes, one the root has no
 * kernel for said.  A kernel not made keeps its ESP copy and the hook
 * exits 2; none made, 1.  A run cut short never leaves a kernel without
 * files, and the next run makes again what is not its sums.  With the TPM
 * on, each kernel listed is sealed again last (swmtool preboot tpm seal):
 * a kernel, an initrd or a command line changed is a boot the TPM must
 * learn.
 */
#define PLAN_PREBOOT_KEEP	"3"
/* The swap's mapper, opened by runit at each boot under a new key. */
#define PLAN_SWAP_MAPPER	"swmswap"
static const char	plan_preboot_hook[] =
	"#!/bin/sh\n"
	"# generated by swmtool install -- byol's boot: its stub, and each\n"
	"# kernel on the ESP, the newest first in the stub's list\n"
	"esp=/boot/efi\n"
	"d=$esp/" KEYS_BYOL_DIR "\n"
	"stub=/" INSTALL_BYOL_TREE "/build/swmstub/byolstub.efi\n"
	"keep=" PLAN_PREBOOT_KEEP "\n"
	"sums=" INSTALL_BYOL_ESP_SUMS "\n"
	"mountpoint -q \"$esp\" || {\n"
	"\techo \"$0: $esp not mounted; boot unchanged\" >&2\n"
	"\texit 1\n"
	"}\n"
	"# The versions to make again, each between slashes (no version has\n"
	"# one): an install's, or update's every kernel.  A removal's goes.\n"
	"make=/\n"
	"gone=\n"
	"case $0 in\n"
	"*/post-remove/*)\n"
	"\t[ -n \"${2:-}\" ] || {\n"
	"\t\techo \"$0: no kernel version; boot unchanged\" >&2\n"
	"\t\texit 1\n"
	"\t}\n"
	"\tgone=$2 ;;\n"
	"*)\n"
	"\t[ $# -eq 0 ] || shift\n"
	"\tfor v; do make=$make$v/; done ;;\n"
	"esac\n"
	"mkdir -p \"$d\" \"$esp/EFI/BOOT\" &&\n"
	"    mkdir -p -m 0700 \"${sums%/*}\" \"$sums\" || exit 1\n"
	"# One run on the ESP at a time: a kernel's install, and tt back's\n"
	"# run in its staged root, each removes the other's .make-*.\n"
	"exec 9>\"$d/.lock\" && flock 9 || exit 1\n"
	"# The ESP is this root's from here, even when a lay below fails: a\n"
	"# rollback staged (tt back) would boot another root on its kernels;\n"
	"# it goes first.  A chroot of the staged root has no store mounted,\n"
	"# and a root with none no stage.\n"
	"! mountpoint -q " SESSION_SWMDATA_ROOT " ||\n"
	"    /usr/local/bin/swmtool store cancel - - "
	    SESSION_SWMDATA_ROOT " ||\n"
	"    echo \"$0: a staged rollback not cancelled\" >&2\n"
	"# A version is made in .make-<v>, a name no version has; what a run\n"
	"# cut short left, and every other dot directory in $d, goes.\n"
	"trap 'rm -rf \"$d\"/.make-* \"$sums\"/.make-*' EXIT\n"
	"trap 'exit 1' HUP INT TERM\n"
	"for e in \"$d\"/.[!.]*/ \"$d\"/..?*/; do\n"
	"\t[ -d \"$e\" ] && rm -rf \"${e%/}\"\n"
	"done\n"
	"rm -f \"$sums\"/.make-*\n"
	"# v on the ESP: its kernel's and initrd's sums, as the hook made it;\n"
	"# the same when its kernel is the root's and those are its sums.\n"
	"made() { (cd \"$d/$1\" && sha256sum vmlinuz initrd) 2>/dev/null; }\n"
	"same() {\n"
	"\tcmp -s \"/boot/vmlinuz-$1\" \"$d/$1/vmlinuz\" &&\n"
	"\t    made \"$1\" | cmp -s - \"$sums/$1\"\n"
	"}\n"
	"# v made again from the root in .make-v, its files synced, each\n"
	"# moved over its old one, then its sums.  Cut short, v is its old\n"
	"# files, its new, or its new kernel with its old initrd: never none,\n"
	"# and not its sums, so the seal refuses it and the next run makes it\n"
	"# again.  Its old seal goes first: sealed to the old files, the\n"
	"# next boot would say tampering; none says the seal is missing.\n"
	"lay() {\n"
	"\tw=.make-$1\n"
	"\trm -rf \"${d:?}/$w\" &&\n"
	"\t    mkdir \"$d/$w\" &&\n"
	"\t    cp \"/boot/vmlinuz-$1\" \"$d/$w/vmlinuz\" &&\n"
	"\t    dracut -q --force --no-hostonly --omit drm --kver \"$1\" \\\n"
	"\t    \"$d/$w/initrd\" < /dev/null &&\n"
	"\t    made \"$w\" > \"$sums/$w\" || return 1\n"
	"\tsync -f \"$d/$w\" \"$sums\" 2>/dev/null || sync\n"
	"\tif [ -e \"$d/$1\" ] && [ ! -d \"$d/$1\" ]; then\n"
	"\t\techo \"$0: $1: not directory on ESP; removed\" >&2\n"
	"\t\trm -f \"$d/$1\" || return 1\n"
	"\tfi\n"
	"\tmkdir -p \"$d/$1\" &&\n"
	"\t    rm -f \"$d/$1/" KEYS_BYOL_TPM_FILE "\" &&\n"
	"\t    mv -f \"$d/$w/vmlinuz\" \"$d/$1/vmlinuz\" &&\n"
	"\t    mv -f \"$d/$w/initrd\" \"$d/$1/initrd\" &&\n"
	"\t    mv -f \"$sums/$w\" \"$sums/$1\" &&\n"
	"\t    rm -rf \"${d:?}/$w\"\n"
	"}\n"
	"# The root's kernels, the newest first, keep of them listed: each\n"
	"# made again when its ESP files are not its sums (planted, changed,\n"
	"# cut short, or none), and each one named.  One not made keeps its\n"
	"# ESP copy, listed when that is its sums, and the hook exits 2.\n"
	"vers=$(for k in /boot/vmlinuz-*; do\n"
	"\t[ -f \"$k\" ] && [ \"${k#/boot/vmlinuz-}\" != \"$gone\" ] &&\n"
	"\t    printf '%s\\n' \"${k#/boot/vmlinuz-}\"\n"
	"done | sort -rV)\n"
	"rc=0\n"
	"n=0\n"
	"list=/\n"
	"kept=/\n"
	"while [ $n -lt $keep ] && IFS= read -r v <&3; do\n"
	"\t[ -n \"$v\" ] || continue\n"
	"\tcase $make in\n"
	"\t*/\"$v\"/*) fresh=1 ;;\n"
	"\t*) fresh=0 ;;\n"
	"\tesac\n"
	"\tif [ $fresh = 1 ] || ! same \"$v\"; then\n"
	"\t\t[ $fresh = 1 ] || [ ! -e \"$d/$v\" ] ||\n"
	"\t\t    echo \"$0: $v: ESP copy not as made; remaking\" >&2\n"
	"\t\tif ! lay \"$v\"; then\n"
	"\t\t\trc=2\n"
	"\t\t\tkept=$kept$v/\n"
	"\t\t\tif same \"$v\"; then\n"
	"\t\t\t\techo \"$0: $v: not made again; old copy\" \\\n"
	"\t\t\t\t    \"listed\" >&2\n"
	"\t\t\telif [ -e \"$d/$v\" ]; then\n"
	"\t\t\t\techo \"$0: $v: not made; ESP copy kept,\" \\\n"
	"\t\t\t\t    \"not listed\" >&2\n"
	"\t\t\t\tcontinue\n"
	"\t\t\telse\n"
	"\t\t\t\techo \"$0: $v: not made; not listed\" >&2\n"
	"\t\t\t\tcontinue\n"
	"\t\t\tfi\n"
	"\t\tfi\n"
	"\tfi\n"
	"\tlist=$list$v/\n"
	"\tn=$((n + 1))\n"
	"done 3<<VERS\n"
	"$vers\n"
	"VERS\n"
	"[ $n -gt 0 ] || {\n"
	"\techo \"$0: no kernel made from /boot; list unchanged\" >&2\n"
	"\texit 1\n"
	"}\n"
	"cp /etc/kernel/cmdline \"$d/cmdline.new\" &&\n"
	"    mv -f \"$d/cmdline.new\" \"$d/cmdline\" || exit 1\n"
	"# The stub laid only when it changed: each lay is a FAT rename.\n"
	"cmp -s \"$stub\" \"$esp/EFI/BOOT/BOOTX64.EFI\" || {\n"
	"\tcp \"$stub\" \"$esp/EFI/BOOT/BOOTX64.EFI.new\" &&\n"
	"\t    mv -f \"$esp/EFI/BOOT/BOOTX64.EFI.new\" \\\n"
	"\t    \"$esp/EFI/BOOT/BOOTX64.EFI\" ||\n"
	"\t    exit 1\n"
	"}\n"
	"printf '%s' \"${list#/}\" | tr / '\\n' > \"$d/kernels.new\" &&\n"
	"    mv -f \"$d/kernels.new\" \"$d/kernels\" || exit 1\n"
	"# Every other version directory goes, and its sums: one the root has\n"
	"# no kernel for (planted, or left) said.  Files stay; a kernel not\n"
	"# made keeps its copy.\n"
	"for e in \"$d\"/*/; do\n"
	"\t[ -d \"$e\" ] || continue\n"
	"\te=${e%/}\n"
	"\tv=${e##*/}\n"
	"\tcase $list$kept in\n"
	"\t*/\"$v\"/*) continue ;;\n"
	"\tesac\n"
	"\t[ -f \"/boot/vmlinuz-$v\" ] || [ \"$v\" = \"$gone\" ] ||\n"
	"\t    echo \"$0: $v: not root kernel; removed, not booted\" >&2\n"
	"\trm -rf \"${d:?}/$v\"\n"
	"done\n"
	"for f in \"$sums\"/*; do\n"
	"\t[ -e \"$f\" ] || continue\n"
	"\tcase $list$kept in\n"
	"\t*/\"${f##*/}\"/*) ;;\n"
	"\t*) rm -f \"$f\" ;;\n"
	"\tesac\n"
	"done\n"
	"# The TPM on: each kernel sealed to what its boot will measure.\n"
	"# A failure costs the next boot the password (D: it halts,\n"
	"# swmtool recover), not the kernel.  No event log (no\n"
	"# securityfs: swmtool update's and recover's chroot): nothing to\n"
	"# seal from; swmtool update seals after the hook.\n"
	"[ -e " TPM_KEK_DIR "/" TPM_KEK_NAME " ] || exit $rc\n"
	"[ -e /sys/kernel/security/tpm0/binary_bios_measurements ] ||\n"
	"    exit $rc\n"
	"/usr/local/bin/swmtool preboot tpm seal ||\n"
	"    echo \"$0: TPM seal failed; next boot asks password or halts "
	"(swmtool recover)\" >&2\n"
	"exit $rc\n";

/*
 * swmtool vm's on a byol root at target, install's and update's: the
 * uplink, when wired, the bridge lan0 for the VMs (swmtool fill
 * byol-lan0), then the build range (fill byol-vm-range), and swmtool
 * ct's user ct (fill byol-ct-user).  No vm user: each VM's qemu runs as
 * its own ids.  Then the guests' bridges, vmfull0, vmguest0 and
 * vmisolated0 (fill byol-vmnat), the same words each run, lan0 left as
 * it is, a VM's vmnat0 its vmfull0, its NICs its nic lines.
 */
static void
plan_byol_vm(const char *target, const char *tool, struct plan *p)
{
	step_cmd(p, "Bridging uplink as lan0", NULL,
	    tool, "fill", "byol-lan0", target, (char *)NULL);
	step_cmd(p, "Laying VM build range", NULL,
	    tool, "fill", "byol-vm-range", target, (char *)NULL);
	step_cmd(p, "Creating ct user", NULL,
	    tool, "fill", "byol-ct-user", target, (char *)NULL);
	step_cmd(p, "Laying guest bridges", NULL,
	    tool, "fill", "byol-vmnat", target, (char *)NULL);
}

void
plan_byol_share(const char *target, const char *tool, struct plan *p)
{
	char	*share = xasprintf("%s" SESSION_SHARE_ROOT, target);
	char	*gid = xasprintf("%d", APPLIANCE_SHARE_GID);

	step_cmd(p, "make share", NULL, "mkdir", "-p", share,
	    (char *)NULL);
	step_cmd(p, "fill share (swmtool fill share)", NULL, tool,
	    "fill", "share", gid, share, (char *)NULL);
	free(share);
	free(gid);
}

/*
 * A byol VM's disk at at: a thin file of INSTALL_BYOL_DISK, an xfs filled
 * by swmtool fill root mounted at mnt (name's, its sets pk and packages
 * ap, no home, lang, dark or light), then given to owner with mode.
 */
static void
byol_vm_disk(struct plan *p, const struct install_answer *ans,
    const char *at, const char *mnt, const char *tool, const char *own,
    const char *kernels, const char *name, const char *pk, const char *ap,
    const char *owner, const char *mode)
{
	char	*desc;
	size_t	 mounted;

	desc = xasprintf("make %s's disk (thin)", name);
	step_cmd(p, desc, NULL, "truncate", "-s", INSTALL_BYOL_DISK, at,
	    (char *)NULL);
	free(desc);
	step_cmd(p, "format it (xfs)", NULL, "mkfs.xfs", "-q", at,
	    (char *)NULL);
	step_cmd(p, "mount it", NULL, "mount", "-o", "loop", at, mnt,
	    (char *)NULL);
	mounted = p->n;
	/*
	 * Dark, the user's choice, in the root too (fill root's dark or
	 * light): a VM takes no environment from the host and its root is
	 * its image.
	 */
	desc = xasprintf("fill %s's root (swmtool fill root)", name);
	step_cmd(p, desc, NULL, tool, "fill", "root", ans->repo, own, kernels,
	    name, pk, ap, "nohome", answer_lang(ans->keyboard), mnt,
	    strcmp(ans->dark, "yes") == 0 ? "dark" : "light", (char *)NULL);
	free(desc);
	step_cmd(p, "unmount it", NULL, "umount", mnt, (char *)NULL);
	p->step[p->n - 1].retries = 10;
	p->step[p->n - 1].undoes = mounted;
	desc = xasprintf("give %s's disk to %s", name, owner);
	step_cmd(p, desc, NULL, "chown", owner, at, (char *)NULL);
	free(desc);
	desc = xasprintf("mode %s", mode);
	step_cmd(p, desc, NULL, "chmod", mode, at, (char *)NULL);
	free(desc);
}

/*
 * byol's sessions laid under target, as a dom0's world session is
 * (appliance_worlds): each root filled by swmtool fill root from repo and
 * own, the worlds' repo, which brings the agent -- a container's a
 * directory, a VM's an xfs on a thin disk file (byol_vm_disk), its uid's
 * alone; a container's home from skel; the share when a session is in
 * it; then each shape a session lists, its disk root's and read by all,
 * as each start runs as a uid of its own (design-disposable rule 15).
 * uid by place past base, as a world's sessions are.
 */
void
plan_byol_sessions(const struct install_answer *ans, size_t base,
    const char *target, const char *tool, const char *own,
    const char *kernels, struct plan *p)
{
	const struct install_session	*s;
	const struct install_shape_def	*d;
	const struct install_shape	*sh;
	char				 root[PATH_MAX], home[PATH_MAX];
	char				*at, *hat, *mnt, *vms, *uid, *ugid;
	char				*desc;
	size_t				 i;
	int				 shared = 0, disks = 0;

	mnt = xasprintf("%s/mnt", target);
	vms = xasprintf("%s" INSTALL_BYOL_DATA "/vm", target);
	for (i = 0; i < ans->nsession; i++)
		disks |= strcmp(ans->session[i].kind, "vm") == 0;
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++)
		disks |= answer_shape_listed(ans, d->name);
	if (disks) {
		step_cmd(p, "make VM disks' directory", NULL, "mkdir", "-p",
		    vms, (char *)NULL);
		step_cmd(p, "make mount point", NULL, "mkdir", "-p", mnt,
		    (char *)NULL);
	}
	for (i = 0; i < ans->nsession; i++) {
		s = &ans->session[i];
		plan_byol_paths(s, root, home, sizeof(root));
		at = xasprintf("%s%s", target, root);
		uid = xasprintf("%zu", APPLIANCE_SESSION_UID + base + i);
		ugid = xasprintf("%s:%s", uid, uid);
		if (strcmp(s->kind, "vm") == 0)
			byol_vm_disk(p, ans, at, mnt, tool, own, kernels,
			    s->name, s->packages, s->apps, ugid, "0600");
		else {
			desc = xasprintf("make %s's root", s->name);
			step_cmd(p, desc, NULL, "mkdir", "-p", at,
			    (char *)NULL);
			free(desc);
			desc = xasprintf("fill %s's root (swmtool fill root)",
			    s->name);
			step_cmd(p, desc, NULL, tool, "fill", "root", ans->repo,
			    own, kernels, s->name, s->packages, s->apps,
			    "home", answer_lang(ans->keyboard), at,
			    strcmp(ans->dark, "yes") == 0 ? "dark" : "light",
			    (char *)NULL);
			free(desc);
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
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++) {
		if (!answer_shape_listed(ans, d->name) ||
		    (sh = answer_shape(ans, d->name)) == NULL)
			continue;
		plan_byol_disk(d->name, root, sizeof(root));
		at = xasprintf("%s%s", target, root);
		byol_vm_disk(p, ans, at, mnt, tool, own, kernels, d->name,
		    sh->packages, sh->apps, "0:0", "0444");
		free(at);
	}
	if (shared)
		plan_byol_share(target, tool, p);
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

/* The uuid a command line's rd.luks.uuid names: install.h. */
int
plan_luks_uuid(FILE *f, char *uuid, size_t cap)
{
	char	 line[4096], *u;
	size_t	 n;

	if (fgets(line, sizeof(line), f) == NULL ||
	    (u = strstr(line, "rd.luks.uuid=")) == NULL)
		return (-1);
	u += strlen("rd.luks.uuid=");
	if ((n = strcspn(u, " \t\n")) == 0 || n >= cap)
		return (-1);
	memcpy(uuid, u, n);
	uuid[n] = '\0';
	return (0);
}

/*
 * The kernel hook run in the root as a kernel's install runs it, each
 * kernel there named: each initrd made again, the stub laid, the list.
 * A kernel that fails (a stale vmlinuz whose modules are gone) is said
 * by the hook and the others listed (its 2); the run fails only when
 * none took, so one broken kernel does not fail every update after.
 */
static const char	update_hook_script[] =
	"set --\n"
	"for k in /boot/vmlinuz-*; do\n"
	"\t[ -f \"$k\" ] && set -- \"$@\" \"${k#/boot/vmlinuz-}\"\n"
	"done\n"
	"rc=0\n"
	INSTALL_BYOL_HOOK " linux \"$@\" || rc=$?\n"
	"[ $rc -eq 2 ] || exit $rc\n";

/*
 * byol's store (install.h): its root image mapped as the root's own
 * device on a loop with direct I/O and 4 KiB sectors (no second page
 * cache of the root), through its LUKS2 by the disk key (a dm-crypt),
 * so a point's freeze is dom0's dm suspend.  attach takes again the
 * loop a run before it left on the image, so a rerun leaks none; close
 * frees each loop on the image, the one its dm names and any a half-done
 * attach left.  boot, the initramfs's attach alone, runs swm-exchange
 * first (a rollback staged); one that fails boots the root as it was.
 * cancel, each stick open's (plan_byol_open), removes a staged one (a
 * clone: a point's, or of the root before), so the root it updates
 * boots.
 */
#define STORE_ROOT	"\"$2" SESSION_STORE_ROOT_SUFFIX "\""
const char	plan_store_script[] =
	"set -eu\n"
	"img=" SESSION_IMAGE_STORE "/" SESSION_STORE_ROOT_IMG "\n"
	"mapped() {\n"
	"\tdmsetup info " STORE_ROOT " >/dev/null 2>&1\n"
	"}\n"
	"store() {\n"
	"\tmkdir -p \"$3\"\n"
	"\tmountpoint -q \"$3\" ||\n"
	"\t    mount -o noexec,nosuid,nodev \"$1\" \"$3\"\n"
	"}\n"
	"# No key, no root: never a keyless map, checked first.\n"
	"haskey() {\n"
	"\t[ -r \"${4:-}\" ] ||\n"
	"\t    { echo \"store $1: no root key\" >&2; exit 1; }\n"
	"}\n"
	"attach() {\n"
	"\tmapped \"$@\" && return 0\n"
	"\thaskey \"$@\"\n"
	"\tstore \"$@\"\n"
	"\t[ -f \"$3/$img\" ] || { echo \"store $1: no $img\" >&2; exit 1; }\n"
	"\tl=\n"
	"\tfor x in $(losetup -n -O NAME -j \"$3/$img\"); do\n"
	"\t\tl=$x; break\n"
	"\tdone\n"
	"\t[ -n \"$l\" ] || l=$(losetup --show -f --direct-io=on "
	"--sector-size 4096 \"$3/$img\")\n"
	"\t# Discards: ttd's hourly trim gives the store back what it freed.\n"
	"\tcryptsetup open --type luks2 --volume-key-file \"$4\" "
	"--disable-keyring --allow-discards \"$l\" " STORE_ROOT "\n"
	"\t[ \"$settle\" = 0 ] || udevadm settle || :\n"
	"}\n"
	"isstore() {\n"
	"\t[ \"$(blkid -o value -s LABEL \"$1\" || :)\" = "
	SESSION_SWMDATA_LABEL " ]\n"
	"}\n"
	"dev() {\n"
	"\tif mapped \"$@\"; then\n"
	"\t\techo \"/dev/mapper/$2" SESSION_STORE_ROOT_SUFFIX "\"\n"
	"\telif isstore \"$1\"; then\n"
	"\t\techo \"store $1: its root is not mapped\" >&2; exit 1\n"
	"\telse echo \"$1\"; fi\n"
	"}\n"
	"# The initramfs's boot waits on no udev settle: its own hook is.\n"
	"settle=1\n"
	"v=$1; shift\n"
	"case $v in\n"
	"open) ! isstore \"$1\" || attach \"$@\" ;;\n"
	"attach) attach \"$@\" ;;\n"
	"boot)\n"
	"\tsettle=0\n"
	"\tif ! mapped \"$@\"; then\n"
	"\t\thaskey \"$@\"\n"
	"\t\tstore \"$@\"\n"
	"\t\t/sbin/swm-exchange \"$3/" SESSION_IMAGE_STORE "\" ||\n"
	"\t\t    echo \"store $1: no rollback; the root as it was\" >&2\n"
	"\tfi\n"
	"\tattach \"$@\" ;;\n"
	"dev) dev \"$@\" ;;\n"
	"mount) mount \"$(dev \"$1\" \"$2\")\" \"$3\" ;;\n"
	"cancel)\n"
	"\t! mountpoint -q \"$3\" || {\n"
	"\t\tn=\"$3/" SESSION_IMAGE_STORE "/" SESSION_STORE_ROOT_NEXT "\"\n"
	"\t\trm -f \"$n\" \"$n.part\"\n"
	"\t\tsync -f \"$3/" SESSION_IMAGE_STORE "\"\n"
	"\t} ;;\n"
	"close)\n"
	"\tif dmsetup info \"$1" SESSION_STORE_ROOT_SUFFIX "\" >/dev/null 2>&1;"
	" then\n"
	"\t\td=$(basename \"$(readlink -f \"/dev/mapper/$1"
	SESSION_STORE_ROOT_SUFFIX "\")\")\n"
	"\t\ts=$(ls \"/sys/block/$d/slaves\")\n"
	"\t\tdmsetup remove --retry \"$1" SESSION_STORE_ROOT_SUFFIX "\"\n"
	"\t\tlosetup -d \"/dev/$s\"\n"
	"\tfi\n"
	"\t[ \"$2\" != - ] && mountpoint -q \"$2\" || exit 0\n"
	"\tfor l in $(losetup -n -O NAME -j \"$2/$img\"); do\n"
	"\t\tlosetup -d \"$l\"\n"
	"\tdone\n"
	"\tumount \"$2\" ;;\n"
	"*) echo \"store: $v?\" >&2; exit 2 ;;\n"
	"esac\n";
#undef STORE_ROOT

void
plan_store_argv(const char *av[PLAN_STORE_ARGV], const char *verb,
    const char *a, const char *b, const char *c, const char *key)
{
	av[0] = "sh";
	av[1] = "-c";
	av[2] = plan_store_script;
	av[3] = "store";
	av[4] = verb;
	av[5] = a;
	av[6] = a != NULL ? b : NULL;
	av[7] = a != NULL && b != NULL ? c : NULL;
	av[8] = av[7] != NULL ? key : NULL;
	av[9] = NULL;
}

/* A step that runs plan_store_script's verb (plan_store_argv). */
static void
step_store(struct plan *p, const char *desc, const char *verb,
    const char *a, const char *b, const char *c, const char *key)
{
	const char	*av[PLAN_STORE_ARGV];

	plan_store_argv(av, verb, a, b, c, key);
	step_cmdv(p, desc, NULL, av);
}

/*
 * The store at boot: dracut's module (90swm-store) in the root, which
 * the kernel hook's dracut puts in every initrd.  Its settled hook waits
 * for the LUKS2 mapping crypt opens (rd.luks.uuid's, dracut's luks-<uuid>),
 * mounts the store and maps the root as SESSION_STORE_ROOTDEV, the root=
 * dracut waits for; its pre-pivot hook moves the store's mount to
 * SESSION_SWMDATA_ROOT in the new root.  And runit's stage 3, after
 * 80-filesystems makes the root read-only: the store synced and frozen,
 * so its log is clean at the next boot (the loop keeps it from going
 * read-only).
 */
static void
plan_store_dracut(const char *target, struct plan *p)
{
	char	*md = xasprintf("%s/usr/lib/dracut/modules.d/90swm-store",
		    target);
	char	*sd = xasprintf("%s/etc/runit/shutdown.d", target);

	step_cmd(p, "make the store's dracut module dir", NULL,
	    "mkdir", "-p", md, sd, (char *)NULL);
	step_write(p, "write the store's dracut module",
	    xasprintf("%s/module-setup.sh", md), xstrdup(
	    "#!/bin/bash\n"
	    "# generated by swmtool install: byol's store\n"
	    "check() { return 0; }\n"
	    "depends() { echo dm crypt; }\n"
	    "installkernel() { instmods loop dm-mod xfs; }\n"
	    "install() {\n"
	    "\tinst_multiple " PLAN_STORE_TOOLS "\n"
	    "\tinst_simple \"$moddir/store.sh\" /sbin/swm-store\n"
	    "\tinst_binary /" INSTALL_BYOL_TREE "/build/bin/swm-exchange/"
	    "swm-exchange /sbin/swm-exchange || return 1\n"
	    "\tinst_hook initqueue/settled 60 \"$moddir/settled.sh\"\n"
	    "\tinst_hook pre-pivot 60 \"$moddir/pivot.sh\"\n"
	    "}\n"), 0755);
	step_write(p, "write the store's script",
	    xasprintf("%s/store.sh", md), xstrdup(plan_store_script), 0755);
	step_write(p, "write the store's settled hook",
	    xasprintf("%s/settled.sh", md), xstrdup(
	    "#!/bin/sh\n"
	    "# generated by swmtool install: byol's store\n"
	    "if getargbool 0 rd.swm.store && [ ! -b " SESSION_STORE_ROOTDEV
	    " ]; then\n"
	    "\tu=$(getarg rd.luks.uuid=)\n"
	    "\t# The root only by the stub's key: dracut's own prompt opened\n"
	    "\t# the store alone, and that boot stops here, said.\n"
	    "\t[ -b \"/dev/mapper/luks-$u\" ] && [ ! -r " KEYS_ROOTKEY_PATH
	    " ] && die \"no root key: boot through the scrotwmos stub\"\n"
	    "\t[ -b \"/dev/mapper/luks-$u\" ] && sh "
	    "/sbin/swm-store boot \"/dev/mapper/luks-$u\" " SESSION_STORE_NAME
	    " /run/" SESSION_STORE_NAME " " KEYS_ROOTKEY_PATH "\n"
	    "fi\n"), 0755);
	step_write(p, "write the store's pivot hook",
	    xasprintf("%s/pivot.sh", md), xstrdup(
	    "#!/bin/sh\n"
	    "# generated by swmtool install: byol's store\n"
	    "if getargbool 0 rd.swm.store && mountpoint -q /run/"
	    SESSION_STORE_NAME "; then\n"
	    "\tmount --move /run/" SESSION_STORE_NAME " \"$NEWROOT"
	    SESSION_SWMDATA_ROOT "\" ||\n"
	    "\t    warn \"the store stays at /run/" SESSION_STORE_NAME "\"\n"
	    "fi\n"), 0755);
	step_write(p, "write the store's shutdown step",
	    xasprintf("%s/85-swm-store.sh", sd), xstrdup(
	    "# generated by swmtool install: byol's store, its log clean\n"
	    "sync\n"
	    "# Frozen only under a root made read-only: a root still written\n"
	    "# would send its pages to a frozen store, and the box would\n"
	    "# hang at its last sync.\n"
	    "o=\n"
	    "while read -r _ m _ f _; do [ \"$m\" != / ] || o=$f; done "
	    "< /proc/mounts\n"
	    "case ,$o, in\n"
	    "*,ro,*) fsfreeze -f " SESSION_SWMDATA_ROOT " 2>/dev/null || : ;;\n"
	    "*) echo \"$0: / not read-only: the store left unfrozen\" >&2 ;;\n"
	    "esac\n"), 0644);
	free(md);
	free(sd);
}

/*
 * The ESP made vfat, of the volume id given (byol's fstab names it), or
 * of mkfs's own with "-"; its twin, when named (a dom0's), made vfat of
 * its own label; a dom0's backup disk, when named, erased whole and made
 * one xfs of the UUID given (its place's address names it); and the swap
 * named filled with ciphertext under a key read from /dev/urandom and
 * never kept (the key size is what is read), so what is used and what is
 * not look alike.  "-" fills nothing: there is no swap, or it is left as
 * it was (swap_fill = no).  After the fill udev is let settle, which may
 * still hold the mapping (a settle that fails or times out is no reason
 * to stop), and the mapping is closed; one cryptsetup still knows after
 * that is closed once more and stops the step, and so the install.  Until
 * that close, a failure -- the close's own included -- settles and closes
 * it (the EXIT trap):
 *   <esp> <its volume id|-> <twin|-> <swap to fill|-> [<backup disk>
 *   <its uuid>]
 */
static const char	format_script[] =
	"set -eu\n"
	"esp=$1 espid=$2 twin=$3 swap=$4 bk=${5:--} bku=${6:-}\n"
	"if [ \"$espid\" = - ]; then set --; else set -- -i \"$espid\"; fi\n"
	"mkfs.vfat -F 32 \"$@\" -n " INSTALL_LABEL_ESP " \"$esp\" >/dev/null\n"
	"if [ \"$twin\" != - ]; then\n"
	"\tmkfs.vfat -F 32 -n " INSTALL_LABEL_TWIN " \"$twin\" >/dev/null\n"
	"fi\n"
	"if [ \"$bk\" != - ]; then\n"
	"\twipefs -a -q \"$bk\"\n"
	"\tmkfs.xfs -q -f -m uuid=\"$bku\" \"$bk\"\n"
	"fi\n"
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
	"\techo \"swap's mapping $m is still there after close\" >&2\n"
	"\texit 1\n"
	"fi\n";

/* A heading for the screen on the step just added (plan_execute). */
static void
step_head(struct plan *p, char *heading)
{
	p->step[p->n - 1].heading = heading;
}

/*
 * An install's root filled, a restore's not: the kernel pinned, the root
 * filled as a world root is, the compositor's config and its record,
 * the sessions.
 */
static void
plan_byol_fill(const struct install_answer *ans, const char *target,
    const char *tool, const char *tree, const char *conf, const char *own,
    const char *kernels, const char *xbpsd, struct plan *p)
{
	/*
	 * The KERNEL SERIES: Void's `linux` metapackage tracks the LTS series
	 * (currently linux6.18), but byol runs the 7.3 series, as the guest
	 * blob and the dev box do.  So ignore `linux` and `linux6.18`; the
	 * fill installs `linux7.3` by name, and the target stays on 7.3 for
	 * later xbps-install too.  byol is a normal Void on its machine: its
	 * firmware comes with base-system.
	 */
	step_cmd(p, "make target xbps.d dir", NULL,
	    "mkdir", "-p", xbpsd, (char *)NULL);
	step_head(p, xstrdup("Void and scrotwmos"));
	step_write(p, "pin kernel series to 7.3",
	    xasprintf("%s/etc/xbps.d/" INSTALL_BYOL_PIN_FILE, target),
	    xstrdup(
	    "# generated by swmtool install -- the kernel pinned to 7.3\n"
	    INSTALL_BYOL_PIN), 0644);

	/*
	 * The root, filled as a world root is (swmtool fill): the Void base,
	 * the kernel, the session essentials, the rescue set, the
	 * answer's sets and the compositor's runtime from the repo; then in
	 * C the scrotwmos tree, the compositor's config and service, the
	 * network, and the serial console's getty.  The user, the keyboard
	 * and the console are words the answer checked; with no console the
	 * argv ends before it.
	 */
	step_cmd(p, "fill root (swmtool fill byol)", NULL,
	    tool, "fill", "byol", ans->repo, ans->packages, ans->user,
	    ans->keyboard, tree, target, ans->serial_console, (char *)NULL);
	/* Its lock reads passwords in the layout its keys.wrap names. */
	step_write(p, "write the passwords' layout",
	    xasprintf("%s/" KEYS_LAYOUT_FILE, target),
	    xasprintf("%s\n", ans->keyboard), 0644);
	step_write(p, "write compositor's config, sessions'",
	    xasprintf("%s/etc/scrotwmos/swm-wl.conf", target), xstrdup(conf),
	    0644);
	step_cmd(p, "record config as written (swmtool fill "
	    "byol-generated)", NULL, tool, "fill", "byol-generated", target,
	    (char *)NULL);
	plan_byol_sessions(ans, 0, target, tool, own, kernels, p);
}

int
plan_compute(const struct install_answer *ans, const char *disk,
    const char *target, const char *tool, const char *rel, const char *conf,
    const char *passphrase, const char *placepw, const char *luks_uuid,
    const char *root_uuid, const char *esp_id, unsigned long swap_mib,
    const char *swap_uuid, struct plan *p)
{
	/* A restore's root comes from its place, filled. */
	int		 fresh = ans->restore == NULL;
	char		*tree = xasprintf("%s/" APPLIANCE_BYOL_NAME, rel);
	char		*own = xasprintf("%s/" APPLIANCE_REPO_NAME, rel);
	char		*kernels = xasprintf("%s/" APPLIANCE_KERNELS_NAME, rel);
	char		*esp = part_name(disk, 1);
	char		*swap = swap_mib != 0 ? part_name(disk, 2) : NULL;
	char		*root = part_name(disk, swap_mib != 0 ? 3 : 2);
	char		*efidir = xasprintf("%s/boot/efi", target);
	char		*devdir = xasprintf("%s/dev", target);
	char		*procdir = xasprintf("%s/proc", target);
	char		*sysdir = xasprintf("%s/sys", target);
	char		*resolv = xasprintf("%s/etc/resolv.conf", target);
	char		*xbpsd = xasprintf("%s/etc/xbps.d", target);
	char		*bootx64 = xasprintf("%s/boot/efi/EFI/BOOT/BOOTX64.EFI",
			    target);
	char		*wpasv = xasprintf("%s/etc/runit/runsvdir/default/"
			    "wpa_supplicant", target);
	char		*zone = xasprintf("/usr/share/zoneinfo/%s", ans->timezone);
	char		*creds, *espuuid = NULL, *u, *gid;
	size_t		 opened = 0, made = 0, mounted = 0, i;
	int		 rc = -1;
	/*
	 * byol is always encrypted: the root partition becomes a LUKS2
	 * container, and everything downstream -- mkfs, mount, fstab --
	 * refers to the opened mapper, not the raw partition.  The ESP stays
	 * plaintext (firmware must read it): byol's stub boots from it, each
	 * kernel beside it, and hands dracut the root's key.  The install's
	 * mapper is named by its partition, so installs to two disks at once
	 * never meet and a re-run to one closes what it left.
	 */
	const char	*leaf = strrchr(root, '/');
	char		*mapname = xasprintf("swmroot-%s", leaf != NULL ?
			    leaf + 1 : root);
	char		*cryptdev = xasprintf("/dev/mapper/%s", mapname);
	char		*rootdev = xasprintf("/dev/mapper/%s"
			    SESSION_STORE_ROOT_SUFFIX, mapname);
	char		*storemnt = xasprintf("%s.store", target);
	char		*storeat = xasprintf("%s" SESSION_SWMDATA_ROOT,
			    target);
	char		*pointsat = xasprintf("%s" SESSION_POINTS_ROOT,
			    target);

	memset(p, 0, sizeof(*p));
	if (passphrase == NULL || luks_uuid == NULL || root_uuid == NULL ||
	    esp_id == NULL || strlen(esp_id) != 8 ||
	    (swap_mib != 0 && swap_uuid == NULL)) {
		warnx("byol: no password, no LUKS, root or ESP id, or no swap "
		    "uuid");
		goto out;
	}
	/*
	 * The filesystems by the ids pinned: the root xfs's UUID
	 * (provision_store_make's mkfs.xfs -m uuid=), the ESP's volume id
	 * (mkfs.vfat -i), named as blkid names it, XXXX-XXXX in capitals.
	 */
	espuuid = xasprintf("%.4s-%.4s", esp_id, esp_id + 4);
	for (u = espuuid; *u != '\0'; u++)
		*u = (char)toupper((unsigned char)*u);

	/*
	 * The disk: a GPT with an ESP, swap when asked, and one root, /boot
	 * on the root.  sfdisk reads this layout on stdin (sgdisk/parted
	 * are not on the box); the ESP is a fixed 512 MiB, the swap
	 * swap_mib under a pinned partition uuid (its crypttab line names
	 * it), and root takes the rest.  The screen says five headings, as
	 * a dom0's install; each step's own label goes to the log.
	 */
	{
		char	*sw = swap_mib != 0 ? xasprintf("size=%luMiB, "
			    "type=swap, uuid=%s, name=\"swap\"\n", swap_mib,
			    swap_uuid) : xstrdup("");

		step_cmd(p, "partition disk (GPT: ESP, swap, root)",
		    NULL, "sfdisk", disk, (char *)NULL);
		/* The ESP install's room check counts (appliance_room). */
		p->step[p->n - 1].input = xasprintf("label: gpt\n"
		    "size=%dMiB, type=uefi, name=\"" INSTALL_PART_ESP "\"\n"
		    "%s"
		    "type=linux, name=\"" INSTALL_LABEL_ROOT "\"\n",
		    INSTALL_BYOL_ESP_MIB, sw);
		free(sw);
	}
	step_head(p, xstrdup(swap != NULL ? "Partitioning: boot, swap, root" :
	    "Partitioning: boot, root"));

	/*
	 * sfdisk re-reads the partition table (BLKRRPART), but the /dev nodes for
	 * the new partitions are created asynchronously by udev -- the next step
	 * (mkfs on esp/root) races that and fails "unable to open <part>: No such
	 * file or directory" on a busy box where udev lags.  Wait for BOTH nodes
	 * to appear (settling udev each poll) before anyone touches them.  The
	 * arguments are the partition paths; up to ~10s, then fail loudly.
	 */
	step_cmd(p, "wait for partition nodes", NULL,
	    "sh", "-c",
	    "_i=0; while [ $_i -lt 50 ]; do _ok=1; "
	    "for _d; do [ -b \"$_d\" ] || _ok=0; done; "
	    "[ $_ok = 1 ] && exit 0; "
	    "udevadm settle 2>/dev/null; sleep 0.2; _i=$((_i+1)); done; "
	    "echo \"partition nodes $* never appeared\" >&2; exit 1",
	    "sh", esp, root, swap, (char *)NULL);

	/*
	 * The ESP made vfat, and the swap filled with random data when
	 * asked (swap_fill), as a dom0's (format_script).  The swap gets a
	 * new key from /dev/urandom at each boot (crypttab, below).
	 */
	step_cmd(p, "format ESP, fill swap", NULL, "sh", "-c",
	    format_script, "format", esp, esp_id, "-", swap != NULL &&
	    strcmp(ans->swap_fill, "yes") == 0 ? swap : "-", (char *)NULL);
	p->step[p->n - 1].clean = 1;
	step_head(p, swap == NULL ? xstrdup("Formatting: boot, encrypted "
	    "root") : xasprintf("Formatting: boot, encrypted root, %lu MiB "
	    "swap%s", swap_mib, strcmp(ans->swap_fill, "yes") == 0 ?
	    ", random fill" : ""));

	/*
	 * Encrypt the root partition.  LUKS2 with an argon2id keyslot (no
	 * boot loader reads the container), a pinned UUID so the kernel
	 * cmdline can name it without depending on a produced value, and
	 * the passphrase fed on stdin (never argv, so it never shows in the
	 * plan).  Then open it; the mapper is what gets a
	 * filesystem.  First tear down any mapper left open by a previous,
	 * half-finished run so a re-run is idempotent; harmless (ignored)
	 * when none is active.
	 */
	step_store(p, "close any stale store (idempotent)", "close", mapname,
	    storemnt, NULL, NULL);
	p->step[p->n - 1].ignore_fail = 1;
	step_cmd(p, "close any stale mapper (idempotent)", NULL,
	    "cryptsetup", "close", mapname, (char *)NULL);
	p->step[p->n - 1].ignore_fail = 1;

	/*
	 * argon2id; a pinned UUID; cipher and key size pinned for
	 * auditability and to survive a defaults change; a raised
	 * iter-time so a fast build box does not bake a weak cost into
	 * the header.  The passphrase is on stdin (never argv), and the
	 * step is marked secret so its stored copy is wiped when the plan
	 * is freed.
	 */
	step_cmd(p, "encrypt root (LUKS2, argon2id)",
	    passphrase,
	    "cryptsetup", "luksFormat", "--type", "luks2",
	    "--pbkdf", "argon2id", "--iter-time", INSTALL_ROOT_ITER_MS,
	    "--key-slot", INSTALL_ROOT_KEYSLOT,
	    "--cipher", "aes-xts-plain64", "--key-size", "512",
	    "--uuid", luks_uuid, "--batch-mode", root, (char *)NULL);
	step_mark_secret(p);
	step_cmd(p, "open encrypted root", passphrase,
	    "cryptsetup", "open", "--type", "luks2", root, mapname,
	    (char *)NULL);
	step_mark_secret(p);
	opened = p->n;
	/*
	 * The store's close undoes the make or the restore even when that
	 * step fails part way: a store mounted, a root mapped, a loop held.
	 * The close takes what is there (plan_store_script).
	 */
	made = p->n;
	/*
	 * The mapper is the store, as a dom0's swmdata: XFS with reflink,
	 * and the root a thin image in it as large as it, its points clones
	 * beside it (swmtool store make, provision_store_make).  The root's
	 * XFS keeps its pinned UUID.
	 */
	if (fresh)
		step_cmd(p, "make the store and the root's image in it (xfs)",
		    NULL, tool, "store", "make", cryptdev, mapname, storemnt,
		    root_uuid, (char *)NULL);
	else {
		/*
		 * A restore: the store, the root's image the place's copy
		 * of the hour, mapped by its header's key; the place's
		 * password and an SMB account's on stdin.
		 */
		step_cmd(p, "make the store, the root's image from its place",
		    placepw, tool, "store", "restore", cryptdev, mapname,
		    storemnt, ans->restore, ans->restore_hour, (char *)NULL);
		step_mark_secret(p);
	}

	step_cmd(p, "mount root", NULL,
	    "mount", rootdev, target, (char *)NULL);
	mounted = p->n;
	step_cmd(p, "make store mountpoint in root", NULL,
	    "install", "-d", "-m", "0700", storeat, (char *)NULL);
	step_cmd(p, "make points mountpoint in root", NULL,
	    "install", "-d", "-m", "0755", pointsat, (char *)NULL);
	/* A restore's login: the answer's user, an account of its root's. */
	if (!fresh)
		step_cmd(p, "the user, an account of the restored root's", NULL,
		    "chroot", target, "id", "-u", ans->user, (char *)NULL);
	step_cmd(p, "make ESP mountpoint", NULL,
	    "mkdir", "-p", efidir, (char *)NULL);
	step_cmd(p, "mount ESP", NULL,
	    "mount", esp, efidir, (char *)NULL);

	if (fresh)
		plan_byol_fill(ans, target, tool, tree, conf, own, kernels,
		    xbpsd, p);

	/* The chroot needs the kernel interfaces bound in. */
	step_cmd(p, "bind /dev into target", NULL,
	    "mount", "--rbind", "/dev", devdir, (char *)NULL);
	step_cmd(p, "bind /proc into target", NULL,
	    "mount", "--rbind", "/proc", procdir, (char *)NULL);
	step_cmd(p, "bind /sys into target", NULL,
	    "mount", "--rbind", "/sys", sysdir, (char *)NULL);
	/*
	 * DNS for the chroot -- only an ONLINE install (ans->repo a URL) needs
	 * it.  An offline install from a bundled local repo has no resolv.conf
	 * in the installer environment and needs none, so a missing source is
	 * not fatal.
	 */
	step_cmd(p, "carry resolv.conf in for chroot's network", NULL,
	    "cp", "/etc/resolv.conf", resolv, (char *)NULL);
	p->step[p->n - 1].ignore_fail = 1;

	/*
	 * fstab and the kernel's command line name the filesystems by the
	 * ids pinned: nothing here depends on a value a command produced,
	 * and another disk's labels (another install's, beside this one)
	 * never stand in.  The root is the store's image by the name the
	 * initramfs maps it as (SESSION_STORE_ROOTDEV), not by its UUID, which
	 * its loop device carries too; the store is the LUKS2 mapping dracut
	 * names by its pinned UUID, at SESSION_SWMDATA_ROOT already from the
	 * initramfs.  The ESP holds the stub's keys: root's alone.
	 */
	step_write(p, "write fstab (by the ids pinned)",
	    xasprintf("%s/etc/fstab", target),
	    xasprintf("# /etc/fstab -- generated by swmtool install\n"
	    SESSION_STORE_ROOTDEV "  /  xfs  defaults  0 1\n"
	    "/dev/mapper/luks-%s  " SESSION_SWMDATA_ROOT
	    "  xfs  noexec,nosuid,nodev  0 0\n"
	    "UUID=%s  /boot/efi  vfat  noatime,umask=0077  0 2\n%s",
	    luks_uuid, espuuid, swap != NULL ?
	    "/dev/mapper/" PLAN_SWAP_MAPPER "  none  swap  defaults,nofail"
	    "  0 0\n" : ""), 0644);
	/*
	 * The swap's crypttab line, the only one: runit opens it at each
	 * boot under a new key from /dev/urandom and makes it swap.  The
	 * root is not in it: dracut opened it, and runit would open it
	 * again, asking the passphrase.
	 */
	if (swap != NULL)
		step_write(p, "write swap's crypttab line",
		    xasprintf("%s/etc/crypttab", target),
		    xasprintf("# /etc/crypttab -- generated by swmtool install"
		    "\n" PLAN_SWAP_MAPPER "  PARTUUID=%s  /dev/urandom  "
		    "swap,cipher=aes-xts-plain64,size=512\n", swap_uuid),
		    0600);
	else if (!fresh)	/* a restore's: the old box's swap line goes */
		step_write(p, "write crypttab, no swap",
		    xasprintf("%s/etc/crypttab", target),
		    xstrdup("# /etc/crypttab -- generated by swmtool "
		    "install\n"),
		    0600);
	/*
	 * Dark, the user's choice: the run script reads it (FILL_DARK).  A
	 * restore's root keeps its own, and its hostname.
	 */
	if (fresh && strcmp(ans->dark, "yes") == 0)
		step_write(p, "mark desktop dark",
		    xasprintf("%s" FILL_DARK, target), xstrdup(""), 0644);
	if (fresh)
		step_write(p, "write hostname",
		    xasprintf("%s/etc/hostname", target),
		    xasprintf("%s\n", ans->hostname), 0644);

	/*
	 * WiFi, when the plan names a network: wpa_supplicant's config,
	 * root's alone and a secret (its key), and its service on; dhcpcd,
	 * already on, takes the address.  A 64-hex key goes bare, a
	 * passphrase quoted.  A restore's root keeps its own.
	 */
	if (fresh && ans->wifi_ssid != NULL) {
		int	hex = strlen(ans->wifi_psk) == 64;

		step_write(p, "write the WiFi network (wpa_supplicant)",
		    xasprintf("%s/etc/wpa_supplicant/wpa_supplicant.conf",
		    target), xasprintf(
		    "# generated by swmtool install\n"
		    "ctrl_interface=/run/wpa_supplicant\n"
		    "ctrl_interface_group=wheel\n"
		    "update_config=1\n"
		    "network={\n"
		    "\tssid=\"%s\"\n"
		    "\tpsk=%s%s%s\n"
		    "}\n", ans->wifi_ssid, hex ? "" : "\"", ans->wifi_psk,
		    hex ? "" : "\""), 0600);
		step_mark_secret(p);
		step_cmd(p, "turn WiFi on (wpa_supplicant)", NULL, "ln", "-sfn",
		    "/etc/sv/wpa_supplicant", wpasv, (char *)NULL);
	}

	{
		/*
		 * The stub's command line: the root by its UUID, its
		 * project quota on (swmtool ct's disk limits); the
		 * container by its pinned UUID, opened by dracut with the
		 * root's key from the stub's initrd; the answer's serial
		 * console beside tty0, so real glass still works.
		 */
		const char	*sc = ans->serial_console;
		char		*cons = sc != NULL ?
		    xasprintf(" console=tty0 console=%s", sc) : xstrdup("");
		char		*kdir = xasprintf("%s/etc/kernel", target);

		step_cmd(p, "make kernel's config dir", NULL,
		    "mkdir", "-p", kdir, (char *)NULL);
		step_write(p, "write kernel's command line",
		    xasprintf("%s/cmdline", kdir),
		    xasprintf("root=" SESSION_STORE_ROOTDEV " ro rootflags="
		    INSTALL_ROOT_QUOTA " quiet loglevel=3 video=efifb:nobgrt%s "
		    "rd.luks.uuid=%s rd.luks.key=" KEYS_ROOTKEY_PATH ":/ "
		    "rd.swm.store\n", cons, luks_uuid),
		    0644);
		free(cons);
		free(kdir);
	}

	/*
	 * The crypt plumbing the kernel side needs: a dracut drop-in forces
	 * the crypt module into the initramfs (host-only detection in a
	 * chroot would see the build host, not the target, so make it
	 * explicit).  No crypttab: dracut opens the root by rd.luks.uuid and
	 * the stub's key, and runit's stage 1 opens each crypttab line again,
	 * asking the passphrase for a root already open.
	 */
	step_write(p, "force dracut crypt module",
	    xasprintf("%s/etc/dracut.conf.d/10-swm-crypt.conf", target),
	    xstrdup("# generated by swmtool install\n"
	    "add_dracutmodules+=\" crypt dm swm-store rootfs-block \"\n"),
	    0644);
	plan_store_dracut(target, p);

	{
		char	*rmdir, *rmhook, *list, *wrap, *kek;

		rmdir = xasprintf("%s/etc/kernel.d/post-remove", target);
		kek = xasprintf("%s" TPM_KEK_DIR "/" TPM_KEK_NAME, target);
		rmhook = xasprintf("%s/60-scrotwmos-efi", rmdir);
		list = xasprintf("%s/" KEYS_BYOL_DIR "/kernels", efidir);
		wrap = xasprintf("%s/" KEYS_BYOL_DIR "/" PROVISION_WRAP_NAME,
		    efidir);

		/*
		 * byol's stub, no boot loader: the kernel hook lays the stub
		 * and each kernel on the ESP (plan_preboot_hook), on a
		 * kernel's install and, by the link, its removal; the base's
		 * reconfigure runs it the first time.
		 */
		step_write(p, "write kernel hook that lays boot stub",
		    xasprintf("%s" INSTALL_BYOL_HOOK, target),
		    xstrdup(plan_preboot_hook), 0755);
		step_head(p, xstrdup("Boot stub and keys"));
		step_cmd(p, "make kernel's remove hooks' dir", NULL,
		    "mkdir", "-p", rmdir, (char *)NULL);
		step_cmd(p, "same hook on kernel's removal", NULL,
		    "ln", "-sfn", "../post-install/60-scrotwmos-efi", rmhook,
		    (char *)NULL);
		/*
		 * The console's keys in the layout, before the initramfs is
		 * made: dracut's disk question (vconsole.conf) and the
		 * login's (rc.conf, runit's) read the password in it.
		 */
		step_write(p, "write console's keyboard (dracut's)",
		    xasprintf("%s/etc/vconsole.conf", target),
		    xasprintf("KEYMAP=%s\n", answer_console(ans->keyboard)),
		    0644);
		step_write(p, "write console's keyboard (runit's)",
		    xasprintf("%s/etc/rc.conf", target),
		    xasprintf("# /etc/rc.conf -- generated by swmtool install\n"
		    "KEYMAP=%s\n", answer_console(ans->keyboard)), 0644);
		step_cmd(p, "reconfigure base (kernel, initramfs, stub)",
		    NULL, "chroot", target, "xbps-reconfigure", "-fa",
		    (char *)NULL);
		/*
		 * The stub's keys, after the kernels: keys.wrap's two slots,
		 * the user's and rescue's, of the passphrase, and the disk
		 * key, a new keyslot of the root's; the layout the stub reads
		 * the passphrase in (swmtool preboot make).
		 */
		step_cmd(p, "byol's boot keys (swmtool preboot make)",
		    passphrase, tool, "preboot", "make", efidir, ans->user,
		    root, ans->keyboard, (char *)NULL);
		step_mark_secret(p);
		/*
		 * The TPM's slot and its KEK on the target's root; nothing
		 * sealed: the install boots the stick, whose PCRs are not
		 * the disk's boot's.  The
		 * first boot asks the password, says why, and the target's
		 * seal service seals.  password: the TPM and the
		 * password's slots and the recovery phrase's, the login
		 * and the password on stdin; the first boot's stub shows
		 * the phrase, and its seal takes the password slots out.
		 */
		if (strcmp(ans->tpm, "yes") == 0) {
			step_cmd(p, "TPM's slot (swmtool preboot tpm ready)",
			    passphrase, tool, "preboot", "tpm", "ready",
			    "--esp", efidir, "--root", target, (char *)NULL);
			step_mark_secret(p);
		} else if (strcmp(ans->tpm, "password") == 0) {
			char	*in = xasprintf("%s\n%s\n", ans->user,
			    passphrase);
			step_cmd(p, "TPM and password's slots "
			    "(swmtool preboot tpm password)", in, tool,
			    "preboot", "tpm", "password", "--esp", efidir,
			    "--root", target, "--luks", root, (char *)NULL);
			step_mark_secret(p);
			explicit_bzero(in, strlen(in));
			free(in);
		} else if (!fresh)
			/* A restore, no TPM: the old box's KEK goes. */
			step_cmd(p, "the old box's TPM KEK out of the root",
			    NULL, "rm", "-f", kek, (char *)NULL);
		/*
		 * Anti-brick: a UEFI box with empty NVRAM boots only the
		 * removable path, \EFI\BOOT\BOOTX64.EFI.  Assert it, a
		 * kernel listed and the keys before we ever reboot -- a
		 * failure halts the installer instead of leaving an
		 * unbootable disk.
		 */
		step_cmd(p,
		    "verify removable EFI boot file exists (anti-brick)",
		    NULL, "test", "-f", bootx64, (char *)NULL);
		step_cmd(p, "verify stub has kernel (anti-brick)", NULL,
		    "test", "-s", list, (char *)NULL);
		step_cmd(p, "verify stub has keys (anti-brick)", NULL,
		    "test", "-s", wrap, (char *)NULL);
		free(rmdir);
		free(rmhook);
		free(list);
		free(wrap);
		free(kek);
	}

	if (fresh) {
		step_cmd(p, "set timezone", NULL, "chroot", target, "ln",
		    "-sf", zone, "/etc/localtime", (char *)NULL);
		step_head(p, xstrdup("Login"));
	}

	/*
	 * Identity.  byol is a normal OS with a login account: the kvm group
	 * and the login user, its shell bash as a session's
	 * (SESSION_DEFAULT_SHELL), its crypt(3) hash set.  wheel is root's,
	 * by the fill's sudoers.d/wheel.  Not video: card* stays root's,
	 * behind the seat; a card with no render node draws with pixman.
	 */
	if (fresh) {
		step_cmd(p, "create kvm group", NULL,
		    "chroot", target, "groupadd", "-f", "kvm", (char *)NULL);
		step_cmd(p, "create login user", NULL,
		    "chroot", target, "useradd", "-m", "-G", "kvm,wheel",
		    "-s", "/bin/bash", ans->user, (char *)NULL);
	}
	/*
	 * Each session's uid, an account on the host by the session's name,
	 * as inside the session: what its files say they are, in /share and
	 * its home, is its name.  No login, no home made: the session's home
	 * is its own.  A restore's root keeps its own.
	 */
	for (i = 0; fresh && i < ans->nsession; i++) {
		char	*suid = xasprintf("%zu", APPLIANCE_SESSION_UID + i);
		char	*shome = xasprintf(INSTALL_BYOL_DATA "/home/%s",
			    ans->session[i].name);

		step_cmd(p, "create a session's group", NULL, "chroot",
		    target, "groupadd", "-g", suid, ans->session[i].name,
		    (char *)NULL);
		step_cmd(p, "create a session's account", NULL, "chroot",
		    target, "useradd", "-M", "-u", suid, "-g", suid, "-d",
		    shome, "-s", "/sbin/nologin", "-c", SESSION_ACCOUNT_GECOS,
		    ans->session[i].name, (char *)NULL);
		free(suid);
		free(shome);
	}
	/*
	 * The share's group, a real one (SESSION_SHARE_HOST_GROUP, the one
	 * session_config_validate takes), its login user in it: the host
	 * session reads and writes what the sessions leave in /share.
	 */
	for (i = 0; i < ans->nsession; i++)
		if (strcmp(ans->session[i].share, "yes") == 0)
			break;
	if (fresh && i < ans->nsession) {
		gid = xasprintf("%d", APPLIANCE_SHARE_GID);
		step_cmd(p, "create the share's group", NULL, "chroot",
		    target, "groupadd", "-g", gid,
		    SESSION_SHARE_HOST_GROUP, (char *)NULL);
		step_cmd(p, "put the login user in it", NULL, "chroot",
		    target, "usermod", "-aG", SESSION_SHARE_HOST_GROUP,
		    ans->user, (char *)NULL);
		free(gid);
	}
	/*
	 * Set the password from its crypt(3) hash via chpasswd on stdin, not
	 * usermod -p on argv: a hash is a secret (offline-crackable), so it
	 * must not sit in the process arguments (visible in ps and in the dry
	 * run).  The step is marked secret so its stored copy is wiped the
	 * instant chpasswd has consumed it.
	 */
	creds = xasprintf("%s:%s\n", ans->user, ans->password_hash);
	step_cmd(p, "set login password (hash, off argv)", creds,
	    "chroot", target, "chpasswd", "--encrypted", (char *)NULL);
	step_mark_secret(p);
	explicit_bzero(creds, strlen(creds));	/* step_cmd copied it */
	free(creds);

	/* The uplink this install went out on; a Wi-Fi one, no lan0. */
	plan_byol_vm(target, tool, p);

	/*
	 * Record exactly which packages this install resolved to, so the
	 * tree it produced is auditable and replayable -- the base repo
	 * floats, so the answer file alone does not pin the output.  The
	 * manifest lands in the config dir the fill made.
	 */
	step_cmd(p, "record package manifest", NULL,
	    "chroot", target, "xbps-query", "-l", (char *)NULL);
	p->step[p->n - 1].outpath =
	    xasprintf("%s/etc/scrotwmos/install-manifest.txt", target);

	/*
	 * The last chroot step (the manifest) may still be releasing the
	 * tree when this runs; retry the unmount a few times against that
	 * transient EBUSY rather than fail the whole install.  Both run
	 * after a failure past the mount and the open they undo: a failed
	 * install leaves nothing mounted or open, so it runs again.
	 */
	step_cmd(p, "unmount target", NULL,
	    "umount", "-R", target, (char *)NULL);
	p->step[p->n - 1].retries = 10;
	p->step[p->n - 1].undoes = mounted;
	step_store(p, "close the store", "close", mapname, storemnt, NULL,
	    NULL);
	p->step[p->n - 1].retries = 10;
	p->step[p->n - 1].undoes = made;

	/* Close the LUKS mapper so the loop/disk is free for the caller. */
	step_cmd(p, "close encrypted root", NULL,
	    "cryptsetup", "close", mapname, (char *)NULL);
	p->step[p->n - 1].retries = 10;
	p->step[p->n - 1].undoes = opened;
	rc = 0;

 out:
	free(tree);
	free(own);
	free(kernels);
	free(esp);
	free(root);
	free(swap);
	free(mapname);
	free(rootdev);
	free(cryptdev);
	free(storemnt);
	free(storeat);
	free(pointsat);
	free(efidir);
	free(devdir);
	free(procdir);
	free(sysdir);
	free(resolv);
	free(xbpsd);
	free(bootx64);
	free(wpasv);
	free(zone);
	free(espuuid);
	return (rc);
}

int
plan_byol_open(const char *root, const char *mapname, const char *target,
    const char *passphrase, const char *keyfile, const char *rootkey,
    struct plan *p)
{
	char		*cryptdev = xasprintf("/dev/mapper/%s", mapname);
	char		*storemnt = xasprintf("%s.store", target);
	const char	*base = strrchr(root, '/');

	memset(p, 0, sizeof(*p));
	/*
	 * The password opens the root first: a wrong one stops the plan
	 * here, nothing written.
	 */
	if (keyfile != NULL)
		step_cmd(p, "open root", NULL, "cryptsetup", "open", "--type",
		    "luks2", "--key-file", keyfile, root, mapname,
		    (char *)NULL);
	else {
		step_cmd(p, "open root", passphrase,
		    "cryptsetup", "open", "--type", "luks2", root, mapname,
		    (char *)NULL);
		step_mark_secret(p);
	}
	step_head(p, xasprintf("Unlocking root %s",
	    base != NULL ? base + 1 : root));
	step_cmd(p, "make mountpoint", NULL, "mkdir", "-p", target,
	    (char *)NULL);
	/*
	 * A store's root is its image, mapped; a byol from before the store
	 * mounts its mapping as it is (plan_store_script's open and mount).
	 */
	step_store(p, "open the store, when the root is in one", "open",
	    cryptdev, mapname, storemnt, rootkey);
	step_store(p, "mount root", "mount", cryptdev, mapname, target, NULL);
	/*
	 * The stick opens a root to change it (update, a session, recover):
	 * the one changed is the one the next boot boots, so a rollback
	 * staged (tt back) goes.
	 */
	step_store(p, "cancel a staged rollback (tt back)", "cancel", "-", "-",
	    storemnt, NULL);
	free(cryptdev);
	free(storemnt);
	return (0);
}

int
plan_byol_update(const char *esp, const char *target, const char *tool,
    const char *rel, int (*sessions)(void *), void *arg, struct plan *p)
{
	char		*tree = xasprintf("%s/" APPLIANCE_BYOL_NAME, rel);
	char		*efidir = xasprintf("%s/boot/efi", target);
	struct step	*s;

	memset(p, 0, sizeof(*p));
	step_cmd(p, "mount ESP", NULL, "mount", esp, efidir,
	    (char *)NULL);
	step_head(p, xstrdup(""));		/* plan_byol_name's */
	/* What install laid from the release, laid again (fill byol). */
	step_cmd(p, "tree, scripts, config (swmtool fill byol-update)", NULL,
	    tool, "fill", "byol-update", tree, target, (char *)NULL);
	/* As install's: lan0 and vm on a box from before them; the bridges. */
	plan_byol_vm(target, tool, p);
	plan_byol_hook(NULL, target, xstrdup(""), p);	/* plan_byol_name's */
	s = plan_push(p);
	s->kind = STEP_CALL;
	s->desc = xstrdup("session roots");
	s->call = sessions;
	s->arg = arg;
	step_head(p, xstrdup("Updating session packages"));
	plan_byol_name(p, "", "", "");
	free(tree);
	free(efidir);
	return (0);
}

void
plan_byol_hook(const char *esp, const char *target, char *heading,
    struct plan *p)
{
	char	*efidir = xasprintf("%s/boot/efi", target);
	char	*devdir = xasprintf("%s/dev", target);
	char	*procdir = xasprintf("%s/proc", target);
	char	*sysdir = xasprintf("%s/sys", target);

	/*
	 * This swmtool's hook, never the root's own: one left by an older
	 * release would make and list what the seal no longer trusts.
	 */
	step_write(p, "write kernel hook",
	    xasprintf("%s" INSTALL_BYOL_HOOK, target),
	    xstrdup(plan_preboot_hook), 0755);
	if (heading != NULL)
		step_head(p, heading);
	if (esp != NULL)
		step_cmd(p, "bind ESP", NULL,
		    "mount", "--bind", esp, efidir, (char *)NULL);

	step_cmd(p, "bind /dev", NULL,
	    "mount", "--rbind", "/dev", devdir, (char *)NULL);
	step_cmd(p, "bind /proc", NULL,
	    "mount", "--rbind", "/proc", procdir, (char *)NULL);
	/*
	 * /sys alone, not its mounts: no securityfs, so the hook seals
	 * nothing under the stick (swmtool update seals after it, by the
	 * root's KEK; recover removes every seal).
	 */
	step_cmd(p, "bind /sys", NULL,
	    "mount", "--bind", "/sys", sysdir, (char *)NULL);
	step_cmd(p, "kernel hook, each kernel (initrd, stub, list)", NULL,
	    "chroot", target, "sh", "-c", update_hook_script, (char *)NULL);
	free(efidir);
	free(devdir);
	free(procdir);
	free(sysdir);
}

void
plan_byol_kernels(const char *esp, const char *target, struct plan *p)
{
	if (strcmp(target, "/") == 0)
		step_cmd(p, "kernel hook, each kernel (initrd, stub, list)",
		    NULL, "sh", "-c", update_hook_script, (char *)NULL);
	else
		plan_byol_hook(esp, target, NULL, p);
}

void
plan_byol_name(struct plan *p, const char *now, const char *was,
    const char *kernels)
{
	const char	*many = strchr(kernels, ',') != NULL ? "s" : "";
	char		*h[2];
	size_t		 i, k;

	if (now[0] == '\0')
		h[0] = xstrdup("Installing scrotwmos");
	else if (was[0] == '\0')
		h[0] = xasprintf("Installing scrotwmos %s", now);
	else if (strcmp(was, now) == 0)
		h[0] = xasprintf("Reinstalling scrotwmos %s", now);
	else
		h[0] = xasprintf("Installing scrotwmos %s (was %s)", now, was);
	if (kernels[0] == '\0')
		h[1] = xstrdup("Installing boot stub");
	else
		h[1] = xasprintf("Installing kernel%s %s, initrd%s, boot stub",
		    many, kernels, many);
	/* The release's step and the boot's: the first two headed. */
	for (i = 0, k = 0; i < p->n && k < 2; i++)
		if (p->step[i].heading != NULL) {
			free(p->step[i].heading);
			p->step[i].heading = h[k++];
		}
}

/*
 * The appliance's two scripts, embedded (sh -c: no file to change under
 * us), each one command, run with PATH their whole environment.  The GPT
 * -- the ESP from 1 MiB, swap when there is some, swmdata the rest but
 * the ESP's twin, the ESP's size a MiB before the disk's end -- each
 * start and size given in the disk's own sectors, bare, so sfdisk places
 * them exactly there and aligns nothing to a grain of its own (the
 * layout, which appliance_parts proves, is the one authority); every old
 * partition start wiped, udev let settle, the new nodes waited for:
 *   <disk> <esp-mib> <swap-mib> <esp> <swap|-> <swmdata> <twin>
 */
static const char	part_script[] =
	"set -eu\n"
	"disk=$1 esp_mib=$2 swap_mib=$3 esp=$4 swap=$5 swmdata=$6 twin=$7\n"
	"m=$((1048576 / $(blockdev --getss \"$disk\")))\n"
	"swap_at=$((m + esp_mib * m))\n"
	"data_at=$((swap_at + swap_mib * m))\n"
	"twin_at=$((($(blockdev --getsize64 \"$disk\") / 1048576 - 1 - "
	"esp_mib) * m))\n"
	"{\n"
	"\tprintf 'label: gpt\\n'\n"
	"\tprintf 'start=%s, size=%s, type=uefi, "
	"name=\"" INSTALL_PART_ESP "\"\\n' "
	"\"$m\" \"$((esp_mib * m))\"\n"
	"\t[ \"$swap_mib\" -eq 0 ] ||\n"
	"\t    printf 'start=%s, size=%s, type=swap, name=\"swap\"\\n' "
	"\"$swap_at\" \"$((swap_mib * m))\"\n"
	"\tprintf 'start=%s, size=%s, type=linux, "
	"name=\"" SESSION_SWMDATA_LABEL "\"\\n' "
	"\"$data_at\" \"$((twin_at - data_at))\"\n"
	"\tprintf 'start=%s, size=%s, type=linux, "
	"name=\"" INSTALL_PART_TWIN "\"\\n' "
	"\"$twin_at\" \"$((esp_mib * m))\"\n"
	"} | sfdisk --quiet --wipe always --wipe-partitions always \"$disk\"\n"
	"udevadm settle 2>/dev/null || :\n"
	"_i=0\n"
	"until [ -b \"$esp\" ] && [ -b \"$swmdata\" ] && [ -b \"$twin\" ] &&\n"
	"    { [ \"$swap\" = - ] || [ -b \"$swap\" ]; }; do\n"
	"\t[ $_i -lt 50 ] || { echo \"partitions never appeared\" >&2; "
	"exit 1; }\n"
	"\tsleep 0.2\n"
	"\t_i=$((_i + 1))\n"
	"done\n";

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
	s->desc = xstrdup("Old boot partition");
	s->call = c->shred;
	s->arg = c->arg;

	step_cmd(p, d->swap != NULL ? "Partitioning: boot, swap, data" :
	    "Partitioning: boot, data", NULL, "sh", "-c",
	    part_script, "parts",
	    disk, mib, smib, d->esp, swap, d->swmdata, d->twin, (char *)NULL);
	p->step[p->n - 1].clean = 1;

	s = plan_push(p);
	s->kind = STEP_CALL;
	s->desc = xstrdup("Partition check");
	s->call = c->parts;
	s->arg = c->arg;

	if (d->swap == NULL)
		fdesc = xasprintf("Formatting: boot%s", d->backup != NULL ?
		    ", backup disk" : "");
	else
		fdesc = xasprintf("Formatting: boot, %lu MiB swap%s%s",
		    d->swap_mib, d->swap_fill ? ", random fill" : "",
		    d->backup != NULL ? ", backup disk" : "");
	step_cmd(p, fdesc, NULL, "sh", "-c", format_script, "format",
	    d->esp, "-", d->twin, fill, d->backup, d->backup_uuid,
	    (char *)NULL);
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
		free(s->heading);
		/*
		 * A secret input is normally wiped the instant its step runs;
		 * this is the backstop for a plan built but never executed (a
		 * dry run) so a passphrase copy is never freed in the clear.
		 */
		if (s->secret) {
			step_secret_free(&s->input);
			step_secret_free(&s->content);
		}
		free(s->input);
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
