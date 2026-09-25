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
 * swmtool fill -- what goes into a world's images, run by provision on
 * each image while it is mounted (its mount path the last word).
 *
 *   swmtool fill root <repo> <agent> <session> <sets> <mnt>
 *	A world root: the Void base, the session essentials and the
 *	world's package sets from repo, and the locale -- one embedded
 *	script, packages_script, the tools we cannot link -- and in C the
 *	rest a session on a read-only root needs: foot's font, bitmap
 *	fonts allowed, the resolver file and the bind targets there to
 *	mount over, the root 0755, the session agent.
 *
 *   swmtool fill home <uid> <mnt>
 *	A world home: /etc/skel copied in, all of it uid's, the top 0700.
 *
 * Only what a world needs, nothing more.
 */

#include "installer/appliance.h"
#include "lib/libsession/session_uid.h"	/* SESSION_UID_FLOOR */

#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The packages every world root has: the base and a session's essentials. */
static const char *const	root_base[] = {
	"base-container",
	/* a shell, a terminal, a menu, the bus */
	"bash", "loksh", "foot", "wmenu", "dbus",
	/* fonts, and X clients through xwayland */
	"terminus-font", "dejavu-fonts-ttf", "xorg-server-xwayland",
	"xwayland-satellite",
	/* the software GL runtime apps need, and TLS roots */
	"mesa-dri", "ca-certificates",
};

/* The locale a world has, and its line in libc-locales. */
#define FILL_LOCALE		"en_US.UTF-8"
#define FILL_LOCALE_LINE	"en_US.UTF-8 UTF-8"

/* The most words xbps-install takes here: the base and every set. */
#define FILL_ARGS_MAX		256

static void
fill_usage(void)
{
	fprintf(stderr, "usage: swmtool fill root <repo> <agent> <session> "
	    "<sets> <mnt>\n"
	    "       swmtool fill home <uid> <mnt>\n");
}

/* <mnt>/<rel> into buf; 0, or -1 when it does not fit. */
static int
under(char *buf, size_t cap, const char *mnt, const char *rel)
{
	int	n = snprintf(buf, cap, "%s/%s", mnt, rel);

	if (n < 0 || (size_t)n >= cap) {
		warnx("%s/%s: too long", mnt, rel);
		return (-1);
	}
	return (0);
}

/* Write len bytes of buf to a new file path, mode.  0, or -1. */
static int
write_file_at(const char *path, const void *buf, size_t len, mode_t mode)
{
	int	fd;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	    O_CLOEXEC, mode)) < 0) {
		warn("%s", path);
		return (-1);
	}
	if (write(fd, buf, len) != (ssize_t)len || fchmod(fd, mode) != 0 ||
	    close(fd) != 0) {
		warn("%s", path);
		(void)close(fd);
		return (-1);
	}
	return (0);
}

/*
 * A world root's packages, one command (sh -c, embedded: no file to change
 * under us): <root> <repo> <locale> <package>....  The repo keys this
 * system trusts, the packages from repo into root (fetched once into this
 * system's cache, so a second slot installs locally), then the locale
 * enabled in libc-locales and generated.
 */
static const char	packages_script[] =
	"set -eu\n"
	"root=$1 repo=$2 locale=$3\n"
	"shift 3\n"
	"mkdir -p \"$root/var/db/xbps/keys\"\n"
	"cp /var/db/xbps/keys/*.plist \"$root/var/db/xbps/keys/\"\n"
	"xbps-install -S -y -r \"$root\" -R \"$repo\" -c /var/cache/xbps "
	"\"$@\"\n"
	"f=$root/etc/default/libc-locales\n"
	"if grep -q \"^#*$locale\" \"$f\" 2>/dev/null; then\n"
	"\tsed -i \"s/^#*$locale.*/$locale/\" \"$f\"\n"
	"else\n"
	"\techo \"$locale\" >> \"$f\"\n"
	"fi\n"
	"xbps-reconfigure -r \"$root\" -f glibc-locales\n";

/* The packages script on mnt: the base and the sets' packages, from repo. */
static int
root_packages(const char *repo, const char *sets, const char *mnt)
{
	const char	*av[FILL_ARGS_MAX + 1];
	char		*words = NULL, *set, *p, *setlist;
	size_t		 n = 0, i;
	int		 rc = -1;

	av[n++] = "sh";
	av[n++] = "-c";
	av[n++] = packages_script;
	av[n++] = "packages";
	av[n++] = mnt;
	av[n++] = repo;
	av[n++] = FILL_LOCALE_LINE;
	for (i = 0; i < sizeof(root_base) / sizeof(root_base[0]); i++)
		av[n++] = root_base[i];
	if ((setlist = strdup(sets)) == NULL) {
		warn("strdup");
		return (-1);
	}
	/* Each set's packages, split into words. */
	for (set = strtok(setlist, ","); set != NULL; set = strtok(NULL, ",")) {
		const char	*pk = answer_pkgset_packages(set);
		char		*cat;

		if (pk == NULL) {
			warnx("no package set %s", set);
			goto out;
		}
		if (asprintf(&cat, "%s%s%s", words != NULL ? words : "",
		    words != NULL ? " " : "", pk) < 0) {
			warn("asprintf");
			goto out;
		}
		free(words);
		words = cat;
	}
	for (p = words != NULL ? strtok(words, " ") : NULL; p != NULL;
	    p = strtok(NULL, " ")) {
		if (n == FILL_ARGS_MAX) {
			warnx("too many packages");
			goto out;
		}
		av[n++] = p;
	}
	av[n] = NULL;
	rc = run_tool("packages", av, NULL);
out:
	free(words);
	free(setlist);
	return (rc);
}

/* The locale the packages script generated, the default. */
static int
root_locale(const char *mnt)
{
	const char	*conf = "LANG=" FILL_LOCALE "\nLC_COLLATE=C\n";
	char		 path[PATH_MAX];

	if (under(path, sizeof(path), mnt, "etc/locale.conf") != 0)
		return (-1);
	return (write_file_at(path, conf, strlen(conf), 0644));
}

/*
 * The desktop: bitmap fonts allowed (Terminus is one), foot's font, and
 * the resolver file there for the dom0's to be bound over.
 */
static int
root_desktop(const char *mnt)
{
	static const char *const	nobitmaps[] = { "70-no-bitmaps.conf",
	    "70-no-bitmaps-and-emoji.conf", "70-no-bitmaps-except-emoji.conf" };
	const char	*foot = "[main]\n"
	    "font=Terminus:style=Bold:pixelsize=18\n"
	    "login-shell=yes\n"
	    "\n"
	    "[scrollback]\n"
	    "lines=10000\n";
	char		 confd[PATH_MAX], path[PATH_MAX];
	struct stat	 sb;
	size_t		 i;

	if (under(confd, sizeof(confd), mnt, "etc/fonts/conf.d") != 0)
		return (-1);
	if (stat(confd, &sb) == 0 && S_ISDIR(sb.st_mode)) {
		for (i = 0; i < sizeof(nobitmaps) / sizeof(nobitmaps[0]); i++)
			if (under(path, sizeof(path), confd, nobitmaps[i]) ==
			    0)
				(void)unlink(path);
		if (under(path, sizeof(path), confd, "70-yes-bitmaps.conf") !=
		    0)
			return (-1);
		(void)unlink(path);
		if (symlink("../../../usr/share/fontconfig/conf.avail/"
		    "70-yes-bitmaps.conf", path) != 0) {
			warn("%s", path);
			return (-1);
		}
	}
	if (under(path, sizeof(path), mnt, "etc/xdg/foot") != 0 ||
	    mkdirs(path, 0755) != 0 ||
	    under(path, sizeof(path), mnt, "etc/xdg/foot/foot.ini") != 0 ||
	    write_file_at(path, foot, strlen(foot), 0644) != 0)
		return (-1);
	if (under(path, sizeof(path), mnt, "etc/resolv.conf") != 0)
		return (-1);
	if (lstat(path, &sb) != 0 && write_file_at(path, "", 0, 0644) != 0)
		return (-1);
	return (0);
}

/*
 * The session's own: the root 0755 (the session's uid traverses it), the
 * mount points a read-only root cannot make at run time (pivot_root's
 * .old_root, the agent's directory, the home's), and the agent.
 */
static int
root_session(const char *mnt, const char *agent, const char *session)
{
	char	path[PATH_MAX], home[PATH_MAX];

	if (chmod(mnt, 0755) != 0) {
		warn("chmod %s", mnt);
		return (-1);
	}
	if (snprintf(home, sizeof(home), "home/%s", session) >=
	    (int)sizeof(home))
		return (-1);
	if (under(path, sizeof(path), mnt, ".old_root") != 0 ||
	    mkdirs(path, 0755) != 0 ||
	    under(path, sizeof(path), mnt, home) != 0 ||
	    mkdirs(path, 0755) != 0 ||
	    under(path, sizeof(path), mnt, "opt/scrotwmd") != 0 ||
	    mkdirs(path, 0755) != 0 ||
	    under(path, sizeof(path), mnt, "opt/scrotwmd/scrotwmd") != 0)
		return (-1);
	return (copy_file(agent, path, 0755));
}

/* A world root. */
static int
fill_root(int argc, char **argv)
{
	const char	*repo, *agent, *session, *sets, *mnt;

	if (argc != 6) {
		fill_usage();
		return (2);
	}
	repo = argv[1];
	agent = argv[2];
	session = argv[3];
	sets = argv[4];
	mnt = argv[5];
	if (mnt[0] != '/' || agent[0] != '/' ||
	    !answer_valid_world_name(session) ||
	    !answer_valid("world_packages", sets) ||
	    !answer_valid("repo", repo)) {
		warnx("fill root: a repo, an agent and a mount by absolute "
		    "path, a world name and its package sets");
		return (2);
	}
	if (root_packages(repo, sets, mnt) != 0 ||
	    root_locale(mnt) != 0 || root_desktop(mnt) != 0 ||
	    root_session(mnt, agent, session) != 0)
		return (1);
	return (0);
}

/*
 * Copy the tree from (a directory) into to (one that exists), every entry
 * uid's: files, directories and links, as they are.  0, or -1.
 */
static int
copy_tree(const char *from, const char *to, uid_t uid)
{
	char		 src[PATH_MAX], dst[PATH_MAX], link[PATH_MAX];
	struct dirent	*de;
	struct stat	 sb;
	ssize_t		 n;
	DIR		*d;
	int		 rc = 0;

	if ((d = opendir(from)) == NULL) {
		warn("%s", from);
		return (-1);
	}
	while (rc == 0 && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		if (under(src, sizeof(src), from, de->d_name) != 0 ||
		    under(dst, sizeof(dst), to, de->d_name) != 0 ||
		    lstat(src, &sb) != 0) {
			rc = -1;
			break;
		}
		if (S_ISDIR(sb.st_mode)) {
			if (mkdir(dst, sb.st_mode & 07777) != 0 ||
			    copy_tree(src, dst, uid) != 0)
				rc = -1;
		} else if (S_ISREG(sb.st_mode)) {
			rc = copy_file(src, dst, sb.st_mode & 0777);
		} else if (S_ISLNK(sb.st_mode)) {
			if ((n = readlink(src, link, sizeof(link) - 1)) < 0) {
				rc = -1;
				break;
			}
			link[n] = '\0';
			if (symlink(link, dst) != 0)
				rc = -1;
		} else
			continue;	/* no device or fifo in a home */
		if (rc == 0 && lchown(dst, uid, uid) != 0)
			rc = -1;
		if (rc != 0)
			warn("%s", dst);
	}
	(void)closedir(d);
	return (rc);
}

/* A world home. */
static int
fill_home(int argc, char **argv)
{
	const char	*mnt;
	char		*end;
	unsigned long	 uid;

	if (argc != 3) {
		fill_usage();
		return (2);
	}
	errno = 0;
	uid = strtoul(argv[1], &end, 10);
	mnt = argv[2];
	if (errno != 0 || *end != '\0' || argv[1][0] == '\0' ||
	    uid < SESSION_UID_FLOOR || uid >= UINT32_MAX || mnt[0] != '/') {
		warnx("fill home: a session uid (from %u) and a mount by "
		    "absolute path", SESSION_UID_FLOOR);
		return (2);
	}
	if (copy_tree("/etc/skel", mnt, (uid_t)uid) != 0 ||
	    chown(mnt, (uid_t)uid, (uid_t)uid) != 0 || chmod(mnt, 0700) != 0) {
		warn("fill home %s", mnt);
		return (1);
	}
	return (0);
}

int
cmd_fill(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "root") == 0)
		return (fill_root(argc - 1, argv + 1));
	if (argc >= 2 && strcmp(argv[1], "home") == 0)
		return (fill_home(argc - 1, argv + 1));
	fill_usage();
	return (2);
}
