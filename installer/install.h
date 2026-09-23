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

#include <stddef.h>	/* size_t */
#include <stdint.h>	/* uint64_t */
#include <stdio.h>	/* FILE */

/*
 * swmtool install -- the disk half of a Void install, packaged as
 * stage 2 of a Void-based install.  It partitions a blank disk,
 * lays a minimal Void base with a kernel and GRUB, then runs
 * installer/bits.sh against the new root.  This header is the seam the
 * unit tests reach through: an answer file parses to a struct, a struct
 * plus a resolved disk computes to an ordered plan, and only the last
 * step -- running the plan -- needs root and a real disk.
 */

/*
 * The answer file: flat key = value, the config idiom (lib/libswm's
 * conf_lex), resolved against the survey.  Every field is required
 * except repo, which defaults to the public Void mirror for the base's
 * libc (dom0 is musl, byol glibc).  The password
 * is a crypt(3) hash, never a cleartext word -- a cleartext `password'
 * key is refused by name so a fleet file cannot carry a secret in the
 * clear.
 */
struct install_answer {
	char	*base;		/* "dom0" (desert; default) or "byol"
				   (Void base-system + a regular userland).
				   dom0 lays only the appliance closure	*/
	char	*keyboard;	/* xkb layout, e.g. "us"			*/
	char	*disk;		/* a rule ("largest-nvme") or a /dev path*/
	char	*hostname;
	char	*user;		/* byol: the login account.  dom0: unused --
				   the boot username is the world selector,
				   dom0 has no login user			*/
	char	*password_hash;	/* crypt(3) hash for that account (byol)	*/
	char	*timezone;	/* e.g. "UTC", "America/Chicago"	*/
	char	*repo;		/* xbps repo URL or local path		*/
	char	*serial_console;/* e.g. "ttyS0,115200"; unset = graphical	*/
	char	*encrypt;	/* "yes" to LUKS the root; unset = plaintext */
	char	*session;	/* default session: "host" (bare) or "container";
				   unset = host.  bits.sh generates dom0.conf	*/
	char	*gpu;		/* "yes" to pass a render node to sessions;
				   unset/"no" = software.  A container session
				   with gpu=yes fails hard where no render node
				   exists (e.g. qemu without virgl)		*/
};

/*
 * The default repo when the answer file names none.  Void keeps its
 * musl packages in a repository of their own under the mirror, so the
 * default follows the base: a dom0 install runs with XBPS_ARCH set to
 * x86_64-musl and finds no repodata for it at the glibc root.
 */
#define INSTALL_REPO_DEFAULT	"https://repo-default.voidlinux.org/current"
#define INSTALL_REPO_DEFAULT_MUSL	INSTALL_REPO_DEFAULT "/musl"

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
	STEP_WRITE	/* write content to path with mode */
};

struct step {
	enum step_kind	  kind;
	char		 *desc;		/* one-line label for the dry run */
	char		**argv;		/* STEP_CMD: NULL-terminated	  */
	char		 *input;	/* STEP_CMD: stdin data, or NULL	  */
	char		 *outpath;	/* STEP_CMD: capture stdout here	  */
	char		 *path;		/* STEP_WRITE: destination	  */
	char		 *content;	/* STEP_WRITE: bytes		  */
	unsigned int	  mode;		/* STEP_WRITE: file mode	  */
	int		  retries;	/* STEP_CMD: extra tries on failure */
	int		  ignore_fail;	/* STEP_CMD: a non-zero exit is not fatal */
	int		  secret;	/* input holds a secret: wipe on free */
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
 * Build the ordered plan for ans onto a blank disk (a /dev path),
 * assembled under the mountpoint target, provisioning scrotwmos with
 * the bits script at bits_path.  plan is zeroed first.  Returns 0; the
 * only failure is allocation, on which it calls err(3) and exits (the
 * int return is kept for callers and a future fallible variant).
 */
int	plan_compute(const struct install_answer *ans, const char *disk,
	    const char *target, const char *bits_path, const char *passphrase,
	    const char *luks_uuid, struct plan *plan);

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
 * Run one STEP_CMD step: fork, exec argv with envp, and reap.  argv[0] is
 * resolved from INSTALL_EXEC_PATH, never from an inherited PATH.  The
 * child's stdin is the step's input on a pipe (else /dev/null), its stdout
 * goes to outpath when set, and every descriptor above stderr is closed
 * before exec.  The caller ignores SIGPIPE (a child that exits before
 * reading its input).  0 on a clean exit(0), -1 otherwise (on stderr).
 */
#define INSTALL_EXEC_PATH	"/usr/sbin:/usr/bin:/sbin:/bin"
int	run_cmd(const struct step *s, char *const envp[]);

/* Free every step and zero the plan. */
void	plan_free(struct plan *plan);

/*
 * The name of partition n on disk, e.g. /dev/sda -> /dev/sda2 but
 * /dev/nvme0n1 -> /dev/nvme0n1p2.  Caller frees.
 */
char	*part_name(const char *disk, int n);

/*
 * Disk selection.  The answer's disk field is either an explicit /dev
 * path -- the operator's deliberate choice, taken as-is -- or a rule
 * resolved against the block devices the machine actually has.
 */
struct blockdev {
	char			name[64];	/* "nvme0n1", "sda"	*/
	unsigned long long	size;		/* bytes		*/
	int			is_nvme;
	int			has_parts;	/* has partition children */
};

/*
 * Scan sysroot (a /sys/block-shaped tree) into out, up to max entries,
 * skipping virtual and removable devices.  Returns the count, or -1.
 * sysroot is a parameter so a fixture can stand in for /sys/block.
 */
int	block_scan(const char *sysroot, struct blockdev *out, size_t max);

/*
 * Resolve rule to a /dev path.  rule is a /dev path (returned as-is) or
 * one of "largest", "largest-nvme", "only".  A rule that lands on a disk
 * that is not blank -- it has partitions or a mounted filesystem -- is
 * refused unless force is set.  sysroot and mounts default to
 * /sys/block and /proc/mounts when NULL (parameters for the tests).
 * Returns a malloc'd /dev path, or NULL with a reason on stderr.
 */
char	*disk_resolve(const char *rule, int force, const char *sysroot,
	    const char *mounts);

/*
 * True if path is a loop device (/dev/loopN) -- a file standing in for a
 * disk.  The executor installs only to one of these unless a real disk
 * is explicitly allowed, so a rule can never destroy a physical disk by
 * accident.
 */
int	disk_is_loop(const char *path);

/* True if path is a block device (stat + S_ISBLK): a real install target. */
int	disk_is_block(const char *path);

/* Where the target is assembled, and the provisioning script. */
#define INSTALL_TARGET		"/mnt"
#define INSTALL_BITS_DEFAULT	"installer/bits.sh"

/*
 * The `swmtool install' subcommand.  argv[0] is "install".  Parses
 * [--dry-run] <answer-file>, resolves the disk, computes the plan, and
 * either prints it (--dry-run) or runs it.  Returns a process exit code.
 */
int	cmd_install(int argc, char **argv);

/* swmtool plan: interactively write an answer file. */
int	cmd_plan(int argc, char **argv);

/* True if s names a real timezone (format + an actual zoneinfo file when the
 * tz database is present).  Lets cmd_plan re-prompt without duplicating the
 * rule that answer_parse enforces. */
int	answer_valid_timezone(const char *s);

/*
 * Encrypted-session-image provisioning (installer/provision.c).
 *
 * In this ONE process, generate a world master, write keys.wrap wrapping it
 * under (user, pass) at wrap_path, then for each of the nsessions names
 * derive keys_data_key(master, name) and LUKS2-format an image at
 * <image_dir>/<name> with that key -- so the boot credential and every
 * image's volume key descend from the SAME master, and the master is never
 * written to disk in the clear (it is wiped before return).  The image is
 * formatted exactly as the daemonless dom0 opens it (LUKS2, aes-xts-plain64,
 * 512-bit key, data at 32768 512-byte sectors, 4096-byte sector) and left
 * with an empty xfs.  Fails closed: an existing wrap/image is never
 * clobbered, and any error removes everything this call created.  Refused
 * before anything is made: a name that fails session_name_valid, a
 * credential the boot stub cannot type (printable ASCII, user at most
 * KEYS_WORLD_USER_MAX, pass 1 to KEYS_WORLD_PASS_MAX), or an image_dir that
 * is not a root-owned directory only root can write.
 * image_bytes 0 means PROVISION_IMAGE_DEFAULT_BYTES.  Returns 0, -1 with a
 * reason on stderr.  Runs as root (it forks cryptsetup/mkfs.xfs).
 *
 * The key material never touches argv/env/logs: the master and the derived
 * keys live only in wiped mlock'd buffers, a shredded temp key-file and a
 * pipe.
 */
#define PROVISION_IMAGE_DEFAULT_BYTES	(1ULL << 30)	/* 1 GiB, sparse */
int	provision_world(const char *wrap_path, const char *user,
	    const char *pass, const char *image_dir,
	    const char *const *sessions, size_t nsessions, uint64_t image_bytes);

#endif /* SWMTOOL_INSTALL_H */
