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

#ifndef SWMTOOL_INSTALL_H
#define SWMTOOL_INSTALL_H

#include <sys/mman.h>	/* munlock */
#include <sys/types.h>	/* mode_t */

#include <err.h>	/* xstrdup */
#include <stddef.h>	/* size_t */
#include <stdint.h>	/* uint64_t */
#include <stdio.h>	/* FILE */
#include <stdlib.h>	/* free */
#include <string.h>	/* xstrdup */

#include "installer/step.h"	/* the steps on the screen */
#include "lib/libsession/blkdisk.h"	/* disk_claim, disk_seq, disk_state */
#include "lib/libsession/session.h"	/* SESSION_STORE_* */

/*
 * swmtool install -- the disk half of a Void install, packaged as
 * stage 2 of the MVP-rides-Void direction.  A byol: it partitions a
 * blank disk, encrypts and fills the root (swmtool fill byol), then lays
 * the boot stub and the login; a dom0 is the appliance (plan_appliance).
 * This header is
 * the seam the unit tests reach through: an answer file parses to a
 * struct, a struct plus a resolved disk computes to an ordered plan, and
 * only the last step -- running the plan -- needs root and a real disk.
 */

/*
 * The shortest secret the installer takes: the LUKS passphrase, and a world
 * password (provision refuses one shorter): one character, never empty.
 * Below INSTALL_PASSPHRASE_ADVISE the installer says so and takes it: the
 * weakest world password bounds the FDE against an offline attack on the
 * ESP, and that is a recommendation, not a rule.
 */
#define INSTALL_PASSPHRASE_MIN		1
#define INSTALL_PASSPHRASE_ADVISE	12

/*
 * byol's password_hash: SHA512crypt (the static swmtool's musl reads no
 * other) at INSTALL_HASH_ROUNDS at least, "$6$rounds=<n>$".  The hash is
 * of byol's one password, the disk's too: a plan that leaks must cost an
 * attacker as the disk does, not crypt's default 5000 rounds.  About half
 * a second on a laptop: the login and the screen lock wait it.
 */
#define INSTALL_HASH_ROUNDS		1000000
#define INSTALL_STR_(x)			#x
#define INSTALL_STR(x)			INSTALL_STR_(x)
#define INSTALL_HASH_ROUNDS_S		INSTALL_STR(INSTALL_HASH_ROUNDS)

/*
 * swmtool install's exit when it refused before writing anything to the
 * disk: the answer, the passwords, the disk's checks, the claim.  1 is a
 * failure after the plan began, 2 a misuse.
 */
#define INSTALL_EXIT_UNWRITTEN	3

/* The smallest swap there is: an answer asks for none, or at least this. */
#define INSTALL_SWAP_MIN_MIB	256
#define INSTALL_SWAP_MIN_MIB_S	INSTALL_STR(INSTALL_SWAP_MIN_MIB)

/*
 * The answer file: flat key = value, the config idiom (lib/libswm's
 * conf_lex), resolved against the survey.  keyboard, disk and timezone
 * are required; the rest default (repo to the public Void mirror) or are
 * the base's own: a byol login, a dom0's worlds (world[name] keys).
 * The password is a crypt(3) hash, never a cleartext word -- a cleartext
 * `password' key is refused by name so a fleet file cannot carry a secret
 * in the clear.
 */
/*
 * A world (dom0): the unit the boot username selects.  Its name is the
 * answer file's selector (world[ab] = ab) and names its images; its kind
 * says its shape.  An A/B world has two slots, two usernames, one home;
 * rescue and decoy have one each.  Passwords are never here: they are
 * asked at install time.
 */
#define INSTALL_WORLDS_MAX	8
struct install_world {
	char	*name;		/* the selector: [a-z][a-z0-9-]{0,15}	*/
	char	*kind;		/* "ab", "rescue" or "decoy"		*/
	char	*users;		/* "marco,marcob" (ab) or one name	*/
	char	*isolation;	/* "container" or "vm"; decoy is a vm	*/
	char	*packages;	/* package sets, "shell,firefox"	*/
	char	*apps;		/* its own packages, "htop,mpv"; "" none */
	char	*net;		/* world_menu's: its network,		*/
	char	*lang;		/* a container's LANG and		*/
	char	*pids_max;	/* process limit; NULL: none		*/
	char	*share;		/* "yes" or "no" (default): its own session
				   in its share, an A/B world's alone	*/
	char	*gpu;		/* "none" (default) or "graphics": a VM's */
	char	*disposables;	/* the shapes it starts, "viewer,browser";
				   "none" (default)			*/
};

/* An A/B world's VM session beyond its own. */
#define INSTALL_SESSIONS_MAX	4
#define INSTALL_WS_MAX		10	/* the compositor's workspace_limit */
struct install_session {
	char	*name;
	char	*world;		/* its world's name			*/
	char	*ws;		/* its workspaces, "3-5" or "4,6"	*/
	char	*net;		/* what it reaches: guest, lan, full, none */
	char	*kind;		/* "vm" (default) or "container"	*/
	char	*packages;	/* its sets; default its world's	*/
	char	*apps;		/* its other packages; its world's	*/
	char	*share;		/* "yes" or "no" (default): in its
				   world's share			*/
	char	*gpu;		/* "none" (default) or "graphics": a VM's */
	char	*disposables;	/* as a world's			*/
};

/*
 * The disposables' shapes (design-disposable rule 2): each a VM of its
 * own a session lists (session_disposable), its image filled once a
 * world, or once a byol, when a session lists it.  Its packages, its
 * own packages and its program are the owner's to pick (shape_*[name]);
 * not given, the shape's (answer_shape_def).
 */
#define INSTALL_SHAPES		2
struct install_shape {
	char	*name;		/* the selector: a shape's name	*/
	char	*packages;	/* its sets				*/
	char	*apps;		/* its other packages			*/
	char	*program;	/* what it runs, program[<name>]	*/
};
struct install_shape_def {
	const char	*name;
	const char	*packages;
	const char	*apps;
	const char	*program;
	const char	*net;	/* its session_net: the owner's caps it */
	const char	*gpu;	/* its session_gpu; NULL none	*/
};

/*
 * byol's sessions: each workspaces of its own, the host keeping one.  A
 * container's root is SESSION_ROOTS_ROOT/<s> and its home
 * INSTALL_BYOL_DATA/home/<s>, bound at /home/<s>; a VM's disk is
 * INSTALL_BYOL_DATA/vm/<s>.img, INSTALL_BYOL_DISK thin; the share is
 * SESSION_SHARE_ROOT, as a dom0's.  byol's scrotwmos tree is
 * INSTALL_BYOL_TREE, under its root.
 */
#define INSTALL_BYOL_SESSIONS_MAX	(INSTALL_WS_MAX - 1)

/*
 * A device approved at install: nic_allow[<addr>] =
 * <vvvv:dddd:ssss:ssss>, a network card the release has not measured,
 * allowed for the net VM; rom_approve[<addr>] = <sha256>, an option ROM
 * approved as F9 approves one.  A dom0's.
 */
#define INSTALL_DEVS_MAX	16
struct install_dev {
	char	*addr;		/* dddd:bb:dd.f, the selector */
	char	*value;		/* the ids, or the ROM's sha256 */
};
#define INSTALL_BYOL_DATA	"/var/lib/scrotwmos"
#define INSTALL_BYOL_DISK	"32G"
#define INSTALL_BYOL_TREE	"usr/lib/scrotwmos"
/*
 * The kernel hook's sums of each kernel it laid on the ESP, on the root:
 * <ver> holds sha256sum's lines for its vmlinuz and initrd.  The seal
 * holds the ESP to them (installer/tpm.c seal_kernels).
 */
#define INSTALL_BYOL_ESP_SUMS	"/etc/swm/esp"
/* byol's kernel hook, on the root (installer/plan.c plan_preboot_hook). */
#define INSTALL_BYOL_HOOK	"/etc/kernel.d/post-install/60-scrotwmos-efi"
/*
 * byol's kernel pinned to the 7.3 series, in its root's etc/xbps.d: Void's
 * linux metapackage and the LTS series ignored (plan.c, fill.c's check).
 */
#define INSTALL_BYOL_PIN_FILE	"00-kernel-7.3.conf"
#define INSTALL_BYOL_PIN	"ignorepkg=linux\nignorepkg=linux6.18\n"
/*
 * The root's mount option for swmtool ct's disk limits, on byol's kernel
 * command line: XFS turns no quota on at a remount.  Install writes it;
 * an update adds it (installer/fill.c).
 */
#define INSTALL_ROOT_QUOTA	"prjquota"
/*
 * byol dark (the answer's dark = yes): this file there, the compositor's
 * run script makes Firefox, GTK and Chromium dark at each start.
 */
#define FILL_DARK		"/etc/scrotwmos/dark"
/* byol's job record, swm-wl -j (scrotwmctl(1)): root's, never cut. */
#define BYOL_JOB_RECORD		"/var/log/swm-wl.jobs"
/* byol's ESP, MiB (plan_compute's), and the least its root takes. */
#define INSTALL_BYOL_ESP_MIB	512
#define INSTALL_BYOL_ROOT_MIN	(4ULL << 30)
/*
 * The terminal's and the bar's font size, pixels: FILL_FONT_PX, or
 * FILL_FONT_PX_HIDPI on a screen of FILL_HIDPI_DPI or more (its EDID's
 * width in cm against its mode's in pixels), read at install on the box.
 */
#define FILL_FONT_PX		18
#define FILL_FONT_PX_S		"18"
#define FILL_FONT_PX_HIDPI	28
#define FILL_HIDPI_DPI		170
int	fill_font_px(const char *sysroot);
/* The browsers' scale at that size: "1.5" at FILL_FONT_PX_HIDPI, else 1.0. */
const char	*fill_scale(int px);
/*
 * A VERSION (mk/version.mk, a tree's with its date after a space)
 * for the screen, into out: its version word, the date dropped, a
 * commit's hex cut to 7, what follows it kept: "0.0.1",
 * "0.0.1+nogit", "0.0.1+g83367b5", "0.0.1+g83367b5.dirty".
 */
void	fill_version_short(const char *v, char *out, size_t cap);
/*
 * A byol update's versions: the stick's tree's (tree) and the box's
 * root's, short (fill_version_short), into now and was ("": none); a
 * stick older than the box refused, said, unless force.  0, or -1.
 */
int	fill_byol_versions(const char *tree, const char *root, int force,
	    char *now, char *was, size_t cap);

/*
 * The ACPI table a TPM 2.0 is announced in: read whether the kernel's TPM
 * driver bound it or not (plan -G's sysfs, a test's box with or without).
 */
#define INSTALL_TPM_ACPI	"/sys/firmware/acpi/tables/TPM2"

struct install_answer {
	char	*base;		/* "dom0" (the appliance, its worlds;
				   default) or "byol" (Void base-system
				   + a regular userland)		*/
	char	*keyboard;	/* xkb layout, e.g. "us"			*/
	char	*disk;		/* a rule ("largest-nvme") or a /dev path*/
	char	*erase;		/* "yes"/"no" (default no): a disk holding
				   data is erased, as --force		*/
	char	*unattended;	/* "yes"/"no" (default no): the media
				   installs this plan from the stick with
				   no question; swmtool itself asks none
				   only under --batch			*/
	char	*hostname;
	char	*user;		/* byol: the login account.  dom0: unused --
				   the boot username is the world selector,
				   dom0 has no login user			*/
	char	*password_hash;	/* crypt(3) hash for that account (byol)	*/
	char	*timezone;	/* e.g. "UTC", "America/Chicago"	*/
	char	*repo;		/* xbps repo URL or local path		*/
	char	*serial_console;/* e.g. "ttyS0,115200"; unset = graphical	*/
	char	*peers;		/* byol: "yes" its sessions reach one
				   another (byol_peers); "no", unset	*/
	char	*wifi_ssid;	/* byol: the WiFi network it joins	*/
	char	*wifi_psk;	/* byol: its passphrase or 64-hex key; a
				   secret, wiped				*/
	char	*network;	/* "dhcp" (default) or "static"		*/
	char	*address;	/* static: CIDR, "192.168.1.20/24"	*/
	char	*gateway;	/* static: "192.168.1.1"		*/
	char	*dns;		/* static: "192.168.1.1" or "a,b"	*/
	char	*allow_hotplug;	/* "yes"/"no" (default no): devices after
				   boot, input and NICs alike		*/
	char	*dev_vm;	/* "yes"/"no" (default no): the empty USB
				   controllers to dev.vm		*/
	char	*points;	/* "yes"/"no" (default yes): a home's
				   points, each hour			*/
	char	*backup_disk;	/* dom0: a /dev/disk/by-id/ disk erased
				   and made the A/B worlds' backup place;
				   NULL none				*/
	char	*swap;		/* dom0 or byol: "auto" (default), "none",
				   or a size, "8G"/"512M"		*/
	char	*swap_fill;	/* dom0 or byol: "yes" (default) fills
				   the swap with ciphertext; "no" leaves
				   that part of the disk as it was	*/
	char	*dark;		/* byol: "yes" (default) dark Firefox,
				   GTK and Chromium (FILL_DARK)	*/
	char	*tpm;		/* byol: "yes" the TPM opens the disk
				   with no password, the password the
				   fallback; "password" the TPM and the
				   password, the recovery phrase the
				   fallback; "no" (default) the password
				   alone				*/
	char	*restore;	/* byol: the place a restore pulls the root
				   from: /dev/... a disk, nfs:... or smb://...;
				   NULL an install			*/
	char	*restore_hour;	/* its copy's hour, YYYYMMDDTHHZ */
	char	*packages;	/* byol: package sets on top of the base;
				   default "shell".  dom0: per world	*/
	struct install_world	world[INSTALL_WORLDS_MAX];
	size_t			nworld;
	struct install_session	vm[INSTALL_WORLDS_MAX * INSTALL_SESSIONS_MAX];
	size_t			nvm;
	/* byol's sessions (session[<s>]): no world, no gpu */
	struct install_session	session[INSTALL_BYOL_SESSIONS_MAX];
	size_t			nsession;
	struct install_dev	nic_allow[INSTALL_DEVS_MAX];
	size_t			nnic_allow;
	struct install_dev	rom_approve[INSTALL_DEVS_MAX];
	size_t			nrom_approve;
	struct install_shape	shape[INSTALL_SHAPES];
	size_t			nshape;
};

/*
 * The value checks, public so the wizard asks again on a bad answer with
 * the parser's own rule (one source of truth).  1: acceptable.
 */
/* Does value pass key's check?  key is any answer key, world keys too. */
int	answer_valid(const char *key, const char *value);
/*
 * Why value fails key's check: the one cause, in words for whoever typed
 * it ("must start with a lowercase letter"), good until the next call;
 * NULL when it passes.
 */
const char	*answer_why(const char *key, const char *value);
/* serial_console split: its port and speed. */
struct serial_console {
	char	port[32];
	char	speed[32];
};
int	answer_serial(const char *s, struct serial_console *c);
/*
 * A path beside this binary, <its directory>/<rel> -- the release
 * directory is exe_near("../release") -- or, rel NULL, the binary itself.
 * Caller frees; NULL if /proc cannot say.
 */
char	*exe_near(const char *rel);
int	tmp_path(char *tmp, size_t cap, const char *name);

/*
 * Read a secret from stdin, echo off on a terminal (plan_gen.c); NULL: EOF
 * or Ctrl-C.  ask_shown: a recovery phrase, shown as typed.
 */
char	*ask_secret(const char *prompt);
char	*ask_shown(const char *prompt);
/* The screen and its scrollback cleared, after a phrase or a secret. */
void	screen_clear(void);
/*
 * The terminal of the person at the prompts, never stdout when that is a
 * pipe to a log (plan_gen.c).  tty_open: an fd to write to, close-on-exec,
 * or -1.  tty_ok: 1 when one is there and stdin is a terminal.
 * tty_write: bytes to it alone (a recovery phrase); 0, or -1.
 */
int	tty_open(void);
int	tty_ok(void);
int	tty_write(const char *s, size_t n);
/* An asked string wiped and freed; NULL is none (preboot.c). */
void	secret_free(char *p);
/*
 * A line to whoever answers the questions, on stderr, with no program
 * name before it: a refusal of an answer, a note (plan_gen.c).
 */
void	say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/*
 * Ask until the answer passes the parser's own check for key (empty_ok:
 * or is empty), saying why it does not (answer_why).  Caller frees.
 */
char	*ask_valid(const char *prompt, const char *def, const char *key,
	    int empty_ok);
/* A line asked, def on an empty one, NULL at EOF; the caller frees. */
char	*ask_line(const char *prompt, const char *def);
/* q answered yes (y, yes) or no (n, no), def on Enter: 1, 0; -1 nothing. */
int	ask_yes(const char *q, int def);
/*
 * Ask until one of a NULL-terminated choice list, each shown by its
 * letter, "(C)ontainer or (V)M [c]", the letter or the word taken in any
 * case; the word, for the caller to free.  ask_name: a list of names
 * the owner gave, shown as the words alone.
 */
char	*ask_choice(const char *prompt, const char *const *choices,
	    const char *def);
char	*ask_name(const char *prompt, const char *const *choices,
	    const char *def);
/* The box's second GPU, plan_gpu's. */
#define PLAN_GPU_NONE	0
#define PLAN_GPU_OTHER	1	/* one or more, none NVIDIA's */
#define PLAN_GPU_NVIDIA	2	/* NVIDIA's among them */
struct plan_held {
	int	kind;			/* PLAN_GPU_* */
	char	name[48];		/* "dddd:bb:dd.f vvvv:dddd", "" none */
	int	shared;			/* a display GPU, which VMs share */
};
/*
 * One world's questions, the install's (ask_world): its kind -- A/B,
 * decoy or rescue -- then its world keys, written to f; its packages
 * checked against repo.  0, or -1 when a question gave nothing.
 */
int	plan_world(FILE *f, const char *repo, const struct plan_held *gpu);
/*
 * A session's package sets (pdef the default) and its other packages,
 * one a line, each checked against repo, as the wizard asks a world's.
 * Caller frees.  0; -1 when a question gave nothing (Ctrl-C, Ctrl-D).
 */
int	plan_pkgs(const char *pdef, const char *repo, char **pk, char **apps);
/*
 * Session s's disposables, as the install asks them, into *list ("none"
 * or a comma list), one that needs a GPU only when gpu (plan_gpu's)
 * shares one; each listed that have[] has not, its package sets,
 * packages and program asked into got[] by its place (answer_shape_def),
 * have[] then set.  0, got freed by plan_shapes_free; -1 when a question
 * gave nothing.
 */
int	plan_disposables(const char *s, const char *repo,
	    const struct plan_held *gpu, char **list, int have[INSTALL_SHAPES],
	    struct install_shape got[INSTALL_SHAPES]);
void	plan_shapes_free(struct install_shape got[INSTALL_SHAPES]);
/*
 * The box's second GPU under sysfs root sys: a display-class function
 * past the display GPU, NVIDIA's first; and whether it has a display
 * GPU, which VMs share (native context or the gfx VM).  An accelerator
 * (class 0x12, an NPU) is held too, but no VM is given one: never named.
 */
void	plan_gpu(const char *sys, struct plan_held *h);
/*
 * Whether a VM takes the held GPU h names, and for what (none, graphics,
 * compute; def the choice offered), on the answer: into *v (the caller
 * frees), with the nvidia set added to *pk (pk NULL: a root already
 * filled) where the GPU needs it.  0, or -1 when the question gave
 * nothing (Ctrl-C, Ctrl-D).
 */
int	plan_ask_gpu(const struct plan_held *h, const char *def, char **v,
	    char **pk);
/* A held GPU's menu. */
extern const char *const	answer_gpu_menu[];
/*
 * What keeps NVIDIA's kernel side, a compiler with it, out of a root, xbps's
 * config there: dkms never runs in a root, the firmware comes signed beside
 * the VM's kernel, the GTK libraries are nvidia-settings' alone.
 */
#define ROOT_NVIDIA_FILE	"10-nvidia.conf"	/* in etc/xbps.d */
#define ROOT_NVIDIA_IGNORE	"ignorepkg=nvidia-dkms\n" \
	"ignorepkg=nvidia-firmware\nignorepkg=nvidia-gtklibs\n"
/*
 * A world's session field: its answer key, the wizard's question, a
 * container's menu or a VM's, and that menu when the dom0 has no network; a
 * kind with no row for a key takes none.
 */
struct world_menu {
	const char		*key;
	const char		*ask;
	int			 vm;
	const char		*def;	/* with a network */
	const char *const	*v;	/* NULL-terminated */
	const char *const	*nonet;	/* v with no network: def, else the
					 * first */
};
/* The i'th menu, NULL past the last: the answer file's and the wizard's. */
const struct world_menu	*world_menu(size_t i);
/* The languages, world_lang's menu: the locales fill enables. */
extern const char *const	answer_langs[];
/* The language keyboard gives (its first layout's, no variant). */
const char	*answer_lang(const char *keyboard);
/*
 * The console map (kbd's) of a layout the boot reads (keys_layout.h), or
 * NULL: the test a new keys.wrap's layout passes.
 */
const char	*answer_console(const char *keyboard);
/* The i'th layout a keyboard question may take, NULL past the last. */
const char	*answer_layout(size_t i);
/* Is gateway another host on the subnet of address (a CIDR)? */
int	answer_valid_gateway(const char *address, const char *gateway);
/* Is s a world's name (the world keys' selector)? */
int	answer_valid_world_name(const char *s);
/* A workspace list, "3-5" or "4,6", none twice: bit n - 1 for n; 0: bad. */
unsigned int	answer_ws(const char *s);
/*
 * Why workspaces ws cannot be a new session's beside used, owner's the
 * rest: another has one (taken), or owner would keep none; NULL: they can.
 */
const char	*answer_ws_room(unsigned int ws, unsigned int used,
	    const char *owner);
/* The i'th package set name, or NULL past the last (the one list). */
const char	*answer_pkgset(size_t i);
/* A package set's packages, space-separated, or NULL for no such set. */
const char	*answer_pkgset_packages(const char *name);
/*
 * What every session has (a shell, a terminal, a menu, the bus, fonts,
 * xwayland, screenshots, software GL, TLS roots): a world root on its
 * base-container, a byol on its base-system.  NULL-terminated.
 */
extern const char *const	answer_essentials[];
/*
 * What says this runs from the install media: the media writes it
 * (make install-media), a build box and an installed root have none.
 */
#define WIZARD_MEDIA_MARK	"/etc/scrotwmos-media"
/* Does the comma list sets name set?  1 or 0. */
int	answer_has_set(const char *sets, const char *set);
/*
 * Is s a disposable's name (answer_shape_def), which no world or session
 * takes, and a root may have?  1 or 0.
 */
int	answer_shape_named(const char *s);
/* Shape i, NULL past the last. */
const struct install_shape_def	*answer_shape_def(size_t i);
/* The answer's shape of that name (its defaults filled); NULL none. */
const struct install_shape	*answer_shape(const struct install_answer *ans,
	    const char *name);
/* Does world w, or one of its sessions, list shape?  1 or 0. */
int	answer_world_shape(const struct install_answer *ans,
	    const struct install_world *w, const char *shape);
/* Does any session of the install, a world's or byol's, list it? */
int	answer_shape_listed(const struct install_answer *ans,
	    const char *shape);
/* Has world w a share: a session of it, its own or one added, in it?  1/0. */
int	answer_world_shares(const struct install_answer *ans,
	    const struct install_world *w);
/*
 * Is world w's home backed up to the plan's backup_disk: an A/B world
 * with a home (a container's)?  1 or 0.
 */
int	answer_world_backup(const struct install_answer *ans,
	    const struct install_world *w);
/*
 * The packages' mirror: glibc, as a byol and the worlds are.  The dom0's
 * own image is ours, not a package install.
 */
#define INSTALL_REPO_DEFAULT	"https://repo-fastly.voidlinux.org/current"

/*
 * Parse path into ans (zeroed first).  Returns 0 on a complete, valid
 * answer; -1 on a parse error, an unknown or duplicate key, a cleartext
 * password, or a missing required field -- the reason is printed to
 * stderr.  On failure ans is left cleaned up (all fields freed/NULL).
 */
int	answer_parse(const char *path, struct install_answer *ans);

/* Free every field of ans and zero it. */
void	answer_free(struct install_answer *ans);

/*
 * The plan.  An answer plus a resolved disk computes to an ordered list
 * of steps; computing is pure, so the whole of it is checked without
 * touching a disk.  A step either runs a command (fork/exec of argv,
 * optionally fed input on stdin) or writes a file -- nothing runs
 * through a shell, so there is no quoting to get wrong.  The disk is
 * partitioned and its filesystems labelled, and fstab and the
 * bootloader reference those labels, so the plan carries no value that
 * only exists once a command has run.
 */
enum step_kind {
	STEP_CMD,	/* fork/exec argv, feeding it input on stdin */
	STEP_WRITE,	/* write content to path with mode */
	STEP_CALL	/* call(arg) in this process: 0, or -1 */
};

struct step {
	enum step_kind	  kind;
	char		 *desc;		/* one-line label for the dry run */
	char		 *heading;	/* what the screen says, or NULL  */
	char		**argv;		/* STEP_CMD: NULL-terminated	  */
	char		 *input;	/* STEP_CMD: stdin data, or NULL	  */
	char		 *outpath;	/* STEP_CMD: capture stdout here	  */
	char		 *path;		/* STEP_WRITE: destination	  */
	char		 *content;	/* STEP_WRITE: bytes		  */
	unsigned int	  mode;		/* STEP_WRITE: file mode	  */
	int		  retries;	/* STEP_CMD: extra tries on failure */
	int		  ignore_fail;	/* STEP_CMD: a non-zero exit is not fatal */
	int		  secret;	/* input holds a secret: wipe on free */
	int		  clean;	/* STEP_CMD: PATH its whole environment */
	size_t		  undoes;	/* 1 + step undone on failure */
	int		(*call)(void *);	/* STEP_CALL */
	void		 *arg;		/* STEP_CALL: the caller's, not freed */
	int		(*become)(uid_t, gid_t); /* STEP_CMD: child's, or NULL */
	uid_t		  uid;		/* STEP_CMD: become's		  */
	gid_t		  gid;
};

struct plan {
	struct step	*step;
	size_t		 n;
	size_t		 cap;
};

/* The filesystem labels the plan assigns and then refers to. */
#define INSTALL_LABEL_ESP	"ESP"
#define INSTALL_LABEL_ROOT	"void-root"
/*
 * The ESP's twin: the appliance's last partition's GPT name and its vfat
 * label, never the ESP's.
 */
#define INSTALL_PART_TWIN	"ESP twin"
/* The ESP's GPT name: esp restore finds a dead ESP beside its twin. */
#define INSTALL_PART_ESP	"EFI System"
#define INSTALL_LABEL_TWIN	"ESPTWIN"
/*
 * byol's root keyslots, each role at its own number and no other, each
 * placed there by preboot_slot_put (a wrong key there killed first):
 *	0 INSTALL_ROOT_KEYSLOT	the password, argon2id at INSTALL_ROOT_ITER_MS
 *				(luksFormat's, preboot passwd's, tpm password
 *				off's); D has none: an install's D kills it at
 *				its first seal.
 *	1 INSTALL_DISK_KEYSLOT	the disk key, pbkdf2 at its floor (preboot
 *				make): the loader's.
 *	31 INSTALL_PHRASE_KEYSLOT the recovery phrase, pbkdf2 (D's).
 * The rule a pending D's clean-up and recover keep (tpm.c, pending_slot):
 * keyslot 0 is killed only when it is argon2 and keyslot 1 holds a key
 * (the disk key there to open the root); an argon2 keyslot at any other
 * number is a password the TPM does not guard, said as an error and
 * never killed.
 */
#define INSTALL_ROOT_ITER_MS	"5000"
#define INSTALL_ROOT_KEYSLOT	"0"
#define INSTALL_DISK_KEYSLOT	"1"
#define INSTALL_PHRASE_KEYSLOT	"31"
/* The install media's one partition (make install-media). */
#define INSTALL_LABEL_MEDIA	"SWMINSTALL"

/*
 * Build the ordered plan for a byol answer onto a blank disk (a /dev
 * path), assembled under the mountpoint target, its root filled by tool
 * (swmtool fill byol) from the release rel (its byol tree, and for the
 * sessions' roots its worlds' repo and kernels), its compositor's config
 * conf (appliance_byol_conf).  plan is zeroed first.  byol is always
 * encrypted: passphrase is its one password (the login's, the boot's,
 * the disk's), and luks_uuid the container's pinned uuid; root_uuid and
 * esp_id (8 hex digits), pinned too, the root xfs's UUID and the ESP's
 * volume id: fstab and the kernel's command line name the filesystems
 * by them, so another disk's labels never stand in; swap_mib of swap
 * (0: none) on a partition of the pinned uuid swap_uuid.
 * Returns 0, or -1 (said) when one is NULL; allocation failure calls
 * err(3) and exits.
 */
int	plan_compute(const struct install_answer *ans, const char *disk,
	    const char *target, const char *tool, const char *rel,
	    const char *conf, const char *passphrase, const char *placepw,
	    const char *luks_uuid, const char *root_uuid, const char *esp_id,
	    unsigned long swap_mib, const char *swap_uuid, struct plan *plan);
/*
 * The LUKS container's uuid that rd.luks.uuid names on f's first line
 * (a kernel command line: /etc/kernel/cmdline, the ESP's copy), into
 * uuid.  0, or -1: none, or not in cap.
 */
int	plan_luks_uuid(FILE *f, char *uuid, size_t cap);
/*
 * byol's update (swmtool update, by the stick), its root opened and
 * mounted at target first (plan_byol_open): the ESP esp under it; the
 * release rel's tree, scripts and config steps laid by tool (swmtool
 * fill byol-update); the kernel hook written again and run in the root
 * for each kernel; then sessions(arg), the sessions' packages.  Its
 * steps named by plan_byol_name once the root is open.  The caller
 * unmounts target and closes the root, after a failure too.  plan is
 * zeroed first.  0, or err(3).
 */
int	plan_byol_update(const char *esp, const char *target,
	    const char *tool, const char *rel, int (*sessions)(void *),
	    void *arg, struct plan *plan);
/*
 * plan_byol_update's steps named: the release's by its version now and
 * the root's was ("": none; now "": unknown), the boot's by the root's
 * kernels (", " between, "": none).
 */
void	plan_byol_name(struct plan *plan, const char *now, const char *was,
	    const char *kernels);
/*
 * byol's root partition root opened by passphrase, or by the key in
 * keyfile when not NULL (swmtool recover's disk key), as mapname and
 * mounted at target: before plan_byol_update, and swmtool session's on
 * the stick.  plan is zeroed first.  0, or err(3).
 */
/*
 * The kernel hook, this swmtool's (written into the root first, heading
 * that step when not NULL), run at target once naming each kernel in its
 * /boot, as a kernel's install runs it: the ESP made from the root
 * (swmtool update's, recover's).  The ESP at target's /boot/efi: esp,
 * its mount point, bound there first, or NULL, mounted there already.
 * /dev and /proc bound, /sys without its mounts: the hook seals nothing.
 * Appended to plan.
 */
void	plan_byol_hook(const char *esp, const char *target, char *heading,
	    struct plan *plan);
/*
 * plan_byol_hook's run at target, or with target "/" the running root's
 * own hook run as it is (its /sys whole: it seals as a kernel's install
 * does).  Appended to plan.
 */
void	plan_byol_kernels(const char *esp, const char *target,
	    struct plan *plan);
/*
 * tt back's second step, after ttd staged SESSION_STORE_ROOT_NEXT: in a
 * mount namespace of its own, the staged root mounted, its kernels laid
 * on the running root's ESP by this swmtool's hook (plan_byol_hook)
 * and sealed as swmtool update seals; one that fails lays the running
 * root's again and cancels the stage.  0, or 1 said.
 */
int	byol_back_kernels(void);
/*
 * byol's restore's store: made on mapping and mounted at mnt
 * (provision_store_fs), its root's image the copy of hour on the place
 * where, a directory the user mounted, read by a place child, and
 * mapped as name's by the place header's key.  The place's password
 * stdin's line.  0, or -1 said.  swmtool store restore's.
 */
int	byol_store_restore(const char *mapping, const char *name,
	    const char *mnt, const char *where, const char *hour);
/*
 * byol's store: the LUKS2 mapping is an XFS store as a dom0's swmdata,
 * its images in SESSION_IMAGE_STORE, the root one of them.  The running
 * byol's store at SESSION_SWMDATA_ROOT, its root mapped by the initramfs
 * as SESSION_STORE_ROOTDEV (SESSION_STORE_NAME's).
 * The store is made by provision_store_make (swmtool store make).
 * plan_store_script's verbs, as sh -c's arguments after $0:
 *   open <mapping> <name> <mnt> <key>   a store mounted at mnt and its
 *       root mapped by key, a file of the disk key (its LUKS2 volume
 *       key); a mapping that is no store left as it is (a byol
 *       from before the store)
 *   attach <mapping> <name> <mnt> <key>   open's, the store known
 *       (provision_store_make)
 *   boot <mapping> <name> <mnt> <key>   attach's, the initramfs's:
 *       swm-exchange first
 *   cancel - - <mnt>   a staged rollback removed (the update's)
 *   dev <mapping> <name>   the root's device: <name>-root's, the
 *       mapping's own when it is no store, an error for a store whose
 *       root is not mapped
 *   mount <mapping> <name> <target>   dev's device mounted at target
 *   close <name> <mnt|->   the root unmapped, each loop on its image
 *       freed, the store unmounted (-: no mount, its namespace gone);
 *       what is not there is skipped
 * plan_store_argv: av (PLAN_STORE_ARGV long) the argv that runs verb
 * with up to four arguments, NULL-ended at the first NULL.  No key, no
 * root: the root is never mapped without one.
 */
/* byol's TPM KEK on the root (installer/tpm.c; the kernel hook reads it). */
#define TPM_KEK_DIR		"/etc/swm"
#define TPM_KEK_NAME		"tpm.kek"
#define PLAN_STORE_ARGV		10
/* Every tool plan_store_script runs, which its dracut module carries. */
#define PLAN_STORE_TOOLS	"basename blkid cryptsetup dmsetup " \
				    "losetup ls mkdir mount mountpoint " \
				    "readlink udevadm umount"
extern const char	plan_store_script[];
void	plan_store_argv(const char *av[PLAN_STORE_ARGV], const char *verb,
	    const char *a, const char *b, const char *c, const char *key);
int	plan_byol_open(const char *root, const char *mapname,
	    const char *target, const char *passphrase, const char *keyfile,
	    const char *rootkey, struct plan *plan);
/*
 * byol's sessions of ans laid under target (the install's, swmtool
 * session's one added): each root filled by tool (swmtool fill root)
 * from ans->repo and own, the worlds' repo, kernels beside it, a
 * container's home, the share when one is in it; each uid by its place
 * past base.  Appended to plan.
 */
void	plan_byol_sessions(const struct install_answer *ans, size_t base,
	    const char *target, const char *tool, const char *own,
	    const char *kernels, struct plan *plan);
/* byol's share under target, made and filled by tool: appended to plan. */
void	plan_byol_share(const char *target, const char *tool,
	    struct plan *plan);
/* byol's disk of VM session or shape name, into disk, cap bytes. */
void	plan_byol_disk(const char *name, char *disk, size_t cap);
/*
 * Where byol keeps session s (INSTALL_BYOL_DATA): into root, a container's
 * directory or a VM's disk, and home, a container's ("" for a VM), each
 * cap bytes.
 */
void	plan_byol_paths(const struct install_session *s, char *root,
	    char *home, size_t cap);

/*
 * The appliance's disk (a dom0 with worlds): an ESP of esp_mib, a swap
 * partition of swap_mib when there is one (0: none), filled or left as it
 * was, swmdata the rest but the ESP's twin, the last partition, the
 * ESP's size; each one's name, made once here and used everywhere.
 */
struct appliance_disk {
	unsigned long	 esp_mib;
	unsigned long	 swap_mib;
	int		 swap_fill;	/* 0: the swap left as it was */
	char		*esp;		/* partition 1 */
	char		*swap;		/* partition 2, or NULL */
	char		*swmdata;	/* partition 3 (2 with no swap) */
	char		*twin;		/* the last: the ESP's twin, esp_mib */
	/* The backup disk, whole, and its file system's UUID; NULL none. */
	char		*backup;
	char		*backup_uuid;
};

/* The appliance's steps in C, each call(arg), and what the last does. */
struct appliance_calls {
	int		(*shred)(void *);	/* the old p1 zeroed */
	int		(*parts)(void *);	/* proved; ESP zeroed */
	int		(*laydown)(void *);	/* worlds, stub last */
	void		 *arg;
	const char	 *what;
};

/*
 * The appliance's plan onto a disk, as d says: c->shred zeroes the old
 * partition 1 (an old install's keys.wrap and sealed disk key: sfdisk and
 * mkfs erase signatures only); one embedded script writes the GPT; c->parts
 * proves each new partition the held disk's, where d puts it, before any
 * is written, and zeroes the ESP; one script makes the ESP vfat and, as
 * d->swap_fill says, fills swap with ciphertext under a key thrown away;
 * with d->backup, one script erases that disk and makes it one xfs of
 * d->backup_uuid, the backup place's (laydown fills it);
 * c->laydown lays the rest down (provision, keys.wrap, the stub last).
 * swmdata is left bare for provision.  plan is zeroed first.  Pure, as
 * plan_compute: 0, or err(3).
 */
int	plan_appliance(const char *disk, const struct appliance_disk *d,
	    const struct appliance_calls *c, struct plan *plan);

/* Print the plan, one step per line, the way --dry-run shows it. */
void	plan_render(const struct plan *plan, FILE *out);

/*
 * Run the plan, step by step, stopping at the first failure.  A command
 * step forks and execs its argv (no shell, so nothing to quote), fed its
 * input on stdin; a write step writes its file.  Returns 0 when every
 * step succeeded, -1 at the first that did not (named on stderr).  This
 * is the destructive half -- it partitions and formats the disk -- so
 * the caller runs it only deliberately and as root.  It mutates the plan:
 * a step marked `secret` has its input wiped the instant that step
 * completes, so a passphrase never outlives its single use.
 */
int	plan_execute(struct plan *plan);

/*
 * A command's usage, one line: of its subcommand sub, the line of t
 * whose sub it is ("usage: swmtool <cmd> <line>"; cmd NULL, a top-level
 * command's table, "usage: swmtool <line>"); sub NULL or none of
 * t's, every sub of t, "usage: swmtool <cmd> <a|b|...> ...".  To stderr.
 */
struct usage_line {
	const char	*sub;
	const char	*line;	/* sub and its words */
};
void	usage_of(const char *cmd, const char *sub,
	    const struct usage_line *t, size_t n);

/*
 * Run one STEP_CMD step: fork, exec argv with envp, and reap.  argv[0] is
 * resolved from INSTALL_EXEC_PATH, never from an inherited PATH.  The
 * child's stdin is the step's input on a pipe (else /dev/null), its stdout
 * goes to outpath when set, its stdout (no outpath) and stderr to the
 * tools' log when exec_log set one, and every descriptor above stderr is
 * closed before exec.  The caller ignores SIGPIPE (a child that exits
 * before reading its input).  0 on a clean exit(0), -1 otherwise (on
 * stderr).
 */
#define INSTALL_EXEC_PATH	"/usr/sbin:/usr/bin:/sbin:/bin"
int	run_cmd(const struct step *s, char *const envp[]);
/*
 * From here on every tool run_cmd starts -- a plan's, run_tool's -- writes
 * its stdout and stderr to fd, the log swmtool install --log opened (a
 * step's outpath keeps its stdout); -1, the caller's, as before.  The
 * caller's own output does not move.
 */
void	exec_log(int fd);
/*
 * A line for the log alone: to exec_log's fd when it set one, else to
 * stdout.  The screen keeps the steps; what a step found goes to the log
 * (the second console).  stdout is flushed first, so the log keeps order.
 */
void	log_only(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/*
 * Run one tool now, outside a plan: argv (no shell), fed input on stdin
 * when non-NULL, with the fixed PATH and nothing else in its environment.
 * 0 on a clean exit(0), or -1 said ("<desc> failed").
 */
int	run_tool(const char *desc, const char *const argv[], char *input);
/* run_tool, its stdout into the file outpath (made, or emptied). */
int	run_tool_out(const char *desc, const char *const argv[], char *input,
	    const char *outpath);
/*
 * run_tool, quiet: nothing said of its exit, its words to the log or
 * nowhere.  Its exit status, or -1 (not run, or killed).
 */
int	run_tool_exit(const char *const argv[], char *input);
/*
 * run_tool, the tool another user's: argv's child become(uid, gid)'s
 * before its exec.  0, or -1 said.
 */
int	run_tool_as(const char *desc, const char *const argv[],
	    int (*become)(uid_t, gid_t), uid_t uid, gid_t gid);
/*
 * run_tool into rel, a new file beneath dirfd, the tool another user's:
 * rel made here first (O_EXCL, never through a link), uid's and gid's,
 * mode; then argv's child become(uid, gid)'s before its exec and writes
 * rel in place.  What the tool reads it reads with that user's rights,
 * never root's.  0, or -1 said: rel gone when made here.
 */
int	run_tool_into(const char *desc, const char *const argv[], int dirfd,
	    const char *rel, mode_t mode, int (*become)(uid_t, gid_t),
	    uid_t uid, gid_t gid);
/*
 * Copy the regular file from to a new file to under dirfd (AT_FDCWD for a
 * path), mode, never through a link; a failure leaves no half copy.  0, or
 * -1.
 */
int	copy_file(const char *from, int dirfd, const char *to, mode_t mode);
/* mkdir -p of path, each new component mode, each one a directory.  0, -1. */
int	mkdirs(const char *path, mode_t mode);

/* Free every step and zero the plan. */
void	plan_free(struct plan *plan);

/*
 * The name of partition n on disk, e.g. /dev/sda -> /dev/sda2 but
 * /dev/nvme0n1 -> /dev/nvme0n1p2.  Caller frees.
 */
char	*part_name(const char *disk, int n);

/*
 * Disk selection.  The answer's disk field is either an explicit /dev
 * path -- the operator's choice of which disk -- or a rule resolved
 * against the block devices the machine actually has.  Both scans (the
 * resolve and the wizard's list) take up to INSTALL_DISKS_MAX.
 */
#define INSTALL_DISKS_MAX	64
struct blockdev {
	char			name[64];	/* "nvme0n1", "sda"	*/
	unsigned long long	size;		/* bytes		*/
	int			is_nvme;
	int			has_parts;	/* has partition children */
	/* removable, or on a USB bus: listed, never a rule's pick */
	int			removable;
	char			model[48];	/* sysfs device/model, or "" */
	char			bus[8];		/* "usb", "sata", "nvme", ... */
	int			install;	/* a partition named swmdata */
	int			media;		/* the install media: never a pick */
	char			esp[64];	/* its partition labelled ESP, or "" */
};

/*
 * Scan sysroot (a /sys/block-shaped tree) into out, up to max entries,
 * skipping virtual devices and empty slots, and flagging removable ones --
 * the kernel's removable flag, or a USB bus (a rule never picks one; the
 * operator can name one).  Each partition's FAT32 label is read from
 * its node under devroot (NULL: none read): the install media and an
 * install's ESP.  Two disks or more labelled as the media: none is the
 * media.  Returns the count, or -1.
 * sysroot is a parameter so a fixture can stand in for /sys/block.
 */
int	block_scan(const char *sysroot, const char *devroot,
	    struct blockdev *out, size_t max);

/*
 * Resolve rule to a /dev path.  rule is a /dev path -- one of the scanned
 * whole disks, or a loop device, or a link under INSTALL_DISK_BYID to a
 * whole disk; never another alias, a partition or a mapper path -- or
 * one of "largest", "largest-nvme", "only", which never pick a
 * removable disk.  A disk in use (mounted, or another device built on it)
 * is always refused, and the install media always; one with partitions
 * unless force is set.  sysroot and mounts default to /sys/block and
 * /proc/mounts when NULL (parameters for the tests); devroot, the nodes'
 * /dev (its labels and its disk/by-id links), is /dev with sysroot NULL,
 * else the fixture's own, or none: a fixture's labels are not read, and
 * a by-id link is read from /dev.
 * Returns a malloc'd /dev path, or NULL with a reason on stderr.
 */
char	*disk_resolve(const char *rule, int force, const char *sysroot,
	    const char *mounts, const char *devroot);
/* Is the disk /dev/<name> under sysroot (NULL: /sys/block) on USB?  1/0. */
int	disk_usb(const char *sysroot, const char *path);
/*
 * Item i of a list of n onto buf at *off, fmt's words after ", " or,
 * before the last, last: "a, b or c" (last " or "), or a comma list
 * (last ", ").  0; -1 when it does not fit: buf stays as it was, a string.
 */
int	list_add(char *buf, size_t cap, size_t *off, size_t i, size_t n,
	    const char *last, const char *fmt, ...)
	    __attribute__((format(printf, 7, 8)));
/*
 * The ESP to update: the partitions labelled ESP that block_scan finds
 * under sysroot, their nodes under devroot; with disk ("sdb"), those on
 * that disk alone.  One is taken.  Two or more are refused with ask NULL
 * (no terminal, a scripted run): "ESP: <n> found; --esp <part>"; else
 * each is listed on out, a line each (its partition, disk, size, bus,
 * model and kind(part, arg): dom0, byol or "-"), and "<label>
 * [<default>]:" asked by ask (ask_line: Ctrl-C ends it) until a listed
 * partition (or /dev/ and its name) or Enter, the default: the first of
 * kind want, else the first.  The path (devroot/<part>) into dev.  0; -1
 * none found (nothing said); -2 refused or ended, said.
 */
int	esp_pick(const char *sysroot, const char *devroot, const char *disk,
	    char *(*ask)(const char *, const char *), const char *label,
	    FILE *out, const char *(*kind)(const char *, void *), void *arg,
	    const char *want, char *dev, size_t cap);
/*
 * byol's root: the partition of the disk at diskdir (its sysfs
 * directory, the ESP's disk) whose LUKS header has the uuid install
 * pinned (rd.luks.uuid), its node under devroot into dev.  No other
 * disk's, and not by its number.  0; -1 said: none, or two.
 */
int	disk_luks_part(const char *diskdir, const char *devroot,
	    const char *uuid, char *dev, size_t cap);

/* Where a plan's disk may be named by its serial: udev's links. */
#define INSTALL_DISK_BYID	"/dev/disk/by-id/"
/*
 * The disk a by-id link names: its target's last component, as
 * /dev/<name>, into out.  udev's links are relative ("../../nvme0n1"); a
 * partition's link gives the partition, which disk_resolve then refuses.
 * 0, or -1 with the reason on stderr.
 */
int	disk_byid(const char *link, char *out, size_t cap);
/*
 * The by-id link to the whole disk name under devroot/disk/by-id, as
 * INSTALL_DISK_BYID and its name, into out: in name order, one by serial
 * over a wwn- one.  0, or -1: none.
 */
int	disk_byid_name(const char *devroot, const char *name, char *out,
	    size_t cap);

/*
 * True if path is a loop device (/dev/loop and digits to the end, never a
 * loop partition) -- a file standing in for a disk.  The executor installs
 * only to one of these unless a real disk is explicitly allowed, so a
 * rule can never destroy a physical disk by accident.
 */
int	disk_is_loop(const char *path);

/* True if path is a block device (stat + S_ISBLK): a real install target. */
int	disk_is_block(const char *path);

/* disk_claim, disk_seq, disk_state: lib/libsession/blkdisk.h. */
/*
 * Is part partition n of the disk held open as diskfd, by the kernel
 * (sysfs: its number, and its parent's device number), starting at start
 * and size long (512-byte sectors; size 0: any)?  1 if so.
 */
int	disk_part_of(int diskfd, const char *part, int n,
	    unsigned long long start, unsigned long long size);
/*
 * The size in bytes of the disk /dev/<name> at path, read where
 * disk_resolve read it: sysroot (NULL: /sys/block).  0 if unknown.
 */
unsigned long long	disk_bytes(const char *sysroot, const char *path);
/*
 * The extent of part, partition n of the disk held open as diskfd by the
 * kernel (as disk_part_of), its GPT name name (NULL: any), in 512-byte
 * sectors (sysfs start, size): 0, or -1 when part is not that.
 */
int	disk_part_extent(int diskfd, const char *part, int n,
	    const char *name, unsigned long long *start,
	    unsigned long long *size);
/*
 * The partition beside part (a partition's dev_t) on its disk whose GPT
 * name is name, its node into out ("/dev/sda4"), by the kernel's sysfs.
 * 0, or -1: none.
 */
int	disk_part_beside(dev_t part, const char *name, char *out,
	    size_t cap);

/* Where the target is assembled. */
#define INSTALL_TARGET		"/mnt"

/*
 * The `swmtool install' subcommand.  argv[0] is "install".  Parses
 * [--dry-run] <answer-file>, resolves the disk, computes the plan, and
 * either prints it (--dry-run) or runs it.  Returns a process exit code.
 */
int	cmd_install(int argc, char **argv);

/* swmtool plan: interactively write an answer file. */
int	cmd_plan(int argc, char **argv);
/* byol's boot stub's keys (preboot.c). */
int	cmd_preboot(int argc, char **argv);
/* The LUKS device rd.luks.uuid names in /etc/kernel/cmdline, into dev. */
int	preboot_luks_dev(char *dev, size_t cap);
struct secret;
struct keys_wrap;
/*
 * byol's login: keys.wrap's user and rescue slots both open with pass,
 * to one master -- with tpm, the KEK, D's slots; NULL, the password
 * slots.  0 with master (KEYS_MASTER_LEN) and the two slots in idx; -1,
 * master zero.
 */
int	preboot_login(const struct keys_wrap *kw, const uint8_t *tpm,
	    const char *user, const char *pass, uint8_t *master, int idx[2]);
/*
 * 1 when the disk dev opens with the key in k (its memfd), in keyslot
 * slot (NULL: any), else 0.
 */
int	preboot_disk_takes(const char *dev, const char *slot,
	    const struct secret *k);
/*
 * dev's keyslots by its luksDump, into kind: 2 a password's (argon2), 1
 * a key's (pbkdf2: the disk key's, the phrase's), 0 none.  0, or -1 said
 * (not LUKS, not read).
 */
#define PREBOOT_KEYSLOTS	32
int	preboot_keyslots(const char *dev, int kind[PREBOOT_KEYSLOTS]);
/*
 * key (its memfd) as dev's keyslot slot, its role's (INSTALL_*_KEYSLOT),
 * made by the key in by: there already, nothing; by's own keyslot,
 * refused; another key there killed first, by by; then added, argon2id
 * when password (INSTALL_ROOT_ITER_MS), else pbkdf2 at its floor.  0, or
 * -1 said.
 */
int	preboot_slot_put(const char *dev, const char *slot,
	    const struct secret *by, const struct secret *key, int password);
/*
 * user's login password nw, under root (the running box's: ""), as the
 * installer hashes it: 0, or -1 said.
 */
int	preboot_login_passwd(const char *root, const char *user,
	    const char *nw);
/*
 * The disk key sealed on the ESP (dirfd, its blob under master) into k,
 * its memfd: what alone opens a root whose header came back from its
 * stripped copy, or one with no password keyslot.  0, or -1.
 */
int	preboot_disk_key(int dirfd, const uint8_t *master, struct secret *k);
/* Where byol's ESP mounts: preboot's and totp's, but --esp. */
#define PREBOOT_ESP	"/boot/efi"
/*
 * byol's directory on the ESP mounted at esp, esp/KEYS_BYOL_DIR, made
 * when mk, opened: the fd, or -1 said ("no byol ESP" when not there).
 */
int	preboot_byol_dir(const char *esp, int mk);
/*
 * byol's root key, the disk key, into k by secret, the password
 * (keys.wrap's rescue slot) or the recovery phrase (its recovery
 * slot): the stick's way to the root.  The master wiped.  0, or -1
 * said.
 */
int	preboot_root_key(int dirfd, const char *secret, struct secret *k);
/* preboot_root_key on esp's keys.wrap, by stdin's first line.  0, or -1. */
int	preboot_root_key_stdin(const char *esp, struct secret *k);
/*
 * swmtool preboot tpm (tpm.c): what "on", "off", "password", "password
 * off", "seal", "pending" or "phrase", byol's ESP at esp; or the
 * install's, root its root: "ready", or "password" with luks, its LUKS;
 * or "seal" with root, a root under the stick (swmtool update's), its
 * key file sealed.  0, -1 said, or -2 for another what,
 * or root or luks where it takes none.
 */
int	preboot_tpm(const char *what, const char *esp, const char *root,
	    const char *luks);
/*
 * byol's boot by keys.wrap in dirfd (KEYS_BYOL_DIR): the password alone,
 * the TPM alone with the password the fallback, or the TPM and the
 * password; -1 said.
 */
#define PREBOOT_TPM_A	0
#define PREBOOT_TPM_B	1
#define PREBOOT_TPM_D	2
int	preboot_tpm_mode(int dirfd);
/* The KEK on the running root (TPM-and-password slots): 0, or -1 said. */
int	preboot_tpm_kek(uint8_t *kek);	/* KEYS_KEK_LEN */
/* swmtool totp on byol (tpm.c): D's TOTP codes on, or off.  0, or -1 said. */
int	preboot_tpm_totp(const char *esp, int on);
/*
 * The TOTP codes (tpm.c; keys.h, "The TOTP codes").  rtc_off: the RTC
 * against the system clock: the stub reads the RTC as UTC, so a clock
 * kept in local time gives it wrong codes; 1 said when they are
 * TOTP_RTC_SKEW s or more apart, else 0, and 0 with no RTC to read.
 * totp_phone: the two secrets at sec, the loader's then the login's,
 * one at a time, each shown for a phone under its name, loader and login,
 * its code typed back, and the screen and its scrollback cleared; 0, or
 * -1 said.  tpm_totp_sealed: dom0's secrets sealed to the loader stub
 * (its PE, stublen bytes) as it leaves PCR 4 and 7, with KEYS_TPM_PCR
 * empty, from this boot's event log (a stick's boot, the loader not the
 * one that booted): KEYS_TOTP_ESP_FILE's bytes in file (TPM2_SEALED_MAX),
 * their length in *flen; 0, or -1 said.
 */
int	rtc_off(void);
int	totp_phone(const char *loader, const char *login,
	    const uint8_t *sec);	/* 2 * KEYS_TOTP_LEN */
int	tpm_totp_sealed(const uint8_t *stub, size_t stublen,
	    const uint8_t *sec, uint8_t *file, size_t *flen);
/*
 * swmtool recover (tpm.c): D made pending with a new password by the
 * recovery phrase, esp the ESP's mount point, dev the root's LUKS;
 * with_root(keyfile, fn, fnarg, arg) opens the root by the key in
 * keyfile, runs fn(its mount point, fnarg) and closes it: fn's return,
 * or 1 when fn succeeded and the root did not close.  0, or -1 said.
 */
int	preboot_tpm_recover(const char *esp, const char *dev,
	    int (*with_root)(const char *, int (*)(const char *, void *),
	    void *, void *), void *arg);

/* A copy of s, or the installer ends. */
static inline char *
xstrdup(const char *s)
{
	char	*p = strdup(s);

	if (p == NULL)
		err(1, "strdup");
	return (p);
}

/*
 * The one end of a secret step's copy (step_mark_secret): its length
 * taken once, before the wipe makes it 0, so the munlock covers what the
 * mlock did; then freed, and *sp NULL.
 */
static inline void
step_secret_free(char **sp)
{
	size_t	n;

	if (*sp == NULL)
		return;
	n = strlen(*sp);
	(void)munlock(*sp, n + 1);
	explicit_bzero(*sp, n);
	free(*sp);
	*sp = NULL;
}

#endif /* SWMTOOL_INSTALL_H */
