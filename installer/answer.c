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
 * The answer-file parser.  It rides lib/libswm's conf_lex for the
 * grammar and owns only the schema: which keys exist, that each is set
 * once, that a cleartext password is refused, and that nothing required
 * is missing.  The lexer never brings the compositor with it, so this
 * tool stays small.
 */

#include "installer/install.h"
#include "lib/libswm/conflex.h"
#include "lib/libsession/session_uid.h"	/* SESSION_SHARE_GROUP */
#include "lib/libsession/session.h"	/* SESSION_SHARE_HOST_GROUP */
#include "lib/libsession/points_hour.h"	/* points_hour_parse */
#include "lib/libkeys/keys.h"		/* KEYS_PLACE_ADDR_MAX */
#include "lib/libkeys/keys_layout.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <err.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * Value validators.  Every answer value flows into a root command or a
 * generated root-owned script, so nothing is trusted: each field is
 * checked against a strict allowlist at parse time.  A validator returns
 * NULL for an acceptable value, else the one cause, in words for whoever
 * typed it (the wizard asks again with them, a plan's line is refused
 * with them).  This is the wall in front of argument injection into
 * useradd/mkfs/chroot and shell injection into the bits-generated
 * service script.
 */
typedef const char *(*validate_fn)(const char *value);

/*
 * The words of a refusal that holds a number or a name, made for the
 * caller that says them next: good until the next refusal is made.
 */
static char	why_buf[128];

/*
 * Why s is not at most max bytes, every one in ok: empty, notok (the
 * words for a byte not in ok), or too long; NULL when it is.
 */
static const char *
charset(const char *s, const char *ok, const char *notok, size_t max)
{
	if (*s == '\0')
		return ("empty");
	if (s[strspn(s, ok)] != '\0')
		return (notok);
	if (strlen(s) > max) {
		(void)snprintf(why_buf, sizeof(why_buf), "longer than %zu "
		    "characters", max);
		return (why_buf);
	}
	return (NULL);
}

#define LOWER	"abcdefghijklmnopqrstuvwxyz"
#define UPPER	"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define DIGIT	"0123456789"

/* An xkb layout: "us", "de", "us,de", "fr-latin1". */
static const char *
v_keyboard(const char *s)
{
	return (charset(s, LOWER DIGIT ",_-+", "x", 32) == NULL ? NULL :
	    "unknown layout");
}

/*
 * The accounts a byol's root holds before the install makes its own: Void's
 * base-files (/etc/passwd, /etc/group), the bus's, which every root has
 * (answer_essentials), and the install's groups.  An account the install
 * makes -- the login user, a session's -- takes none: useradd and groupadd
 * would refuse it with the disk already filled.  The system accounts
 * packages add carry a leading _, which no name here may.
 */
static const char *const	account_held[] = {
	"root", "nobody", "bin", "sys", "kmem", "wheel", "tty", "tape",
	"daemon", "floppy", "disk", "lp", "dialout", "audio", "video", "utmp",
	"adm", "cdrom", "optical", "mail", "storage", "scanner", "network",
	"kvm", "input", "plugdev", "usbmon", "sgx", "nogroup", "users",
	"xbuilder", "dbus", SESSION_SHARE_HOST_GROUP,
};

/* Whether an install may make an account by this name: 0 or -1. */
static int
account_free(const char *s)
{
	size_t	i;

	for (i = 0; i < sizeof(account_held) / sizeof(account_held[0]); i++)
		if (strcmp(s, account_held[i]) == 0)
			return (-1);
	return (0);
}

/*
 * A login name: a lowercase letter, then the usual set, and free
 * (account_free).  Never a leading _ -- the system accounts' mark (the
 * dom0 compositor is _swm): an install never makes or names one.
 */
static const char *
v_user(const char *s)
{
	if (account_free(s) != 0)
		return ("a system name");
	if (s[0] != '\0' && strchr(LOWER, (unsigned char)s[0]) == NULL)
		return ("must start with a lowercase letter");
	return (charset(s, LOWER DIGIT "_-", "lowercase letters, digits, _ "
	    "and - only", 32));
}

/* A hostname label set: alnum, dot, hyphen; must start alnum. */
static const char *
v_hostname(const char *s)
{
	if (s[0] != '\0' && strchr(LOWER UPPER DIGIT, (unsigned char)s[0]) ==
	    NULL)
		return ("must start with a letter or a digit");
	return (charset(s, LOWER UPPER DIGIT ".-", "letters, digits, dots "
	    "and hyphens only", 63));
}

/*
 * byol's password_hash: "$6$rounds=<n>$<salt>$<hash>", n at least
 * INSTALL_HASH_ROUNDS, in the crypt charset: it is of the disk's password
 * too, so a cheaper one is refused (install.h).
 */
static const char *
v_hash(const char *s)
{
	static const char	 pre[] = "$6$rounds=";
	unsigned long		 n = 0;
	const char		*d;

	if (charset(s, LOWER UPPER DIGIT "./$=", "x", 256) != NULL ||
	    strncmp(s, pre, sizeof(pre) - 1) != 0)
		return ("not a $6$rounds= hash");
	for (d = s + sizeof(pre) - 1; *d >= '0' && *d <= '9' &&
	    n < INSTALL_HASH_ROUNDS; d++)
		n = n * 10 + (unsigned long)(*d - '0');
	while (*d >= '0' && *d <= '9')
		d++;
	if (*d != '$')
		return ("not a $6$rounds= hash");
	return (n >= INSTALL_HASH_ROUNDS ? NULL : "fewer than "
	    INSTALL_HASH_ROUNDS_S " rounds (it is of disk's password too)");
}

/*
 * A restore's place, its shape: a directory the user mounted, its path
 * (install.c parses it whole, place_dir_parse, before a disk is touched).
 */
static const char *
v_restore(const char *s)
{
	return (s[0] == '/' && strlen(s) < KEYS_PLACE_ADDR_MAX &&
	    strpbrk(s, " \t") == NULL ? NULL : "not a path from /");
}

/* An hour, YYYYMMDDTHHZ, a real one: a copy's name (points_hour). */
static const char *
v_hour(const char *s)
{
	time_t	t;

	return (points_hour_parse(s, &t) == 0 ? NULL : "not an hour such as "
	    "20261125T1400Z");
}

/*
 * A WiFi network's name: 1 to 32 bytes, printable, no '"' or '\\' (it
 * is quoted in wpa_supplicant.conf).
 */
static const char *
v_ssid(const char *s)
{
	size_t	i, n = strlen(s);

	if (n == 0)
		return ("empty");
	if (n > 32)
		return ("longer than 32 characters");
	for (i = 0; i < n; i++)
		if (s[i] < 0x20 || s[i] > 0x7e || s[i] == '"' || s[i] == '\\')
			return ("printable characters only, no \" or \\");
	return (NULL);
}

/*
 * Its key: the passphrase, 8 to 63 printable bytes with no '"' or '\\',
 * or the 64 hex digits wpa_passphrase derives.
 */
static const char *
v_psk(const char *s)
{
	size_t	i, n = strlen(s);

	if (n == 64 && strspn(s, DIGIT "abcdefABCDEF") == 64)
		return (NULL);
	if (n < 8 || n > 63)
		return ("8 to 63 characters, or 64 hex digits");
	for (i = 0; i < n; i++)
		if (s[i] < 0x20 || s[i] > 0x7e || s[i] == '"' || s[i] == '\\')
			return ("printable characters only, no \" or \\");
	return (NULL);
}

/*
 * A real timezone.  Format first: alnum and /_+-, no '..' traversal, starts
 * alnum.  Then, when the tz database is present, the value must name an ACTUAL
 * zone file under /usr/share/zoneinfo -- the install makes /etc/localtime point
 * there, so a merely-well-formed name like "Foo/Bar" would give a dangling
 * symlink and a wrong clock.  On a host with no tzdata the format check stands
 * alone (the charset above already forbids '..' and shell metachars, so the
 * stat path is safe to build).
 */
static const char *
v_timezone(const char *s)
{
	struct stat	st;
	char		path[512];

	if (strstr(s, "..") != NULL ||
	    strchr(LOWER UPPER DIGIT, (unsigned char)s[0]) == NULL ||
	    charset(s, LOWER UPPER DIGIT "/_+-", "x", 64) != NULL)
		return ("unknown timezone");
	if (stat("/usr/share/zoneinfo", &st) == 0 && S_ISDIR(st.st_mode)) {
		if (snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", s) >=
		    (int)sizeof(path))
			return ("unknown timezone");
		/* not a real zone (or a directory) */
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
			return ("unknown timezone");
	}
	return (NULL);
}

/*
 * A disk: a rule word, a /dev path with a safe charset, or a name under
 * /dev/disk/by-id (INSTALL_DISK_BYID), one component: the serial's dots
 * and colons too.  The backup disk by that name alone: sdX moves.
 */
static const char *
v_byid(const char *s)
{
	const size_t	n = sizeof(INSTALL_DISK_BYID) - 1;

	if (strncmp(s, INSTALL_DISK_BYID, n) != 0 || strcmp(s + n, ".") == 0 ||
	    strcmp(s + n, "..") == 0 ||
	    charset(s + n, LOWER UPPER DIGIT "_-.:", "x", 128) != NULL)
		return ("not a disk named by its serial");
	return (NULL);
}

static const char *
v_disk(const char *s)
{
	if (strcmp(s, "largest") == 0 || strcmp(s, "largest-nvme") == 0 ||
	    strcmp(s, "only") == 0)
		return (NULL);
	if (strncmp(s, INSTALL_DISK_BYID, sizeof(INSTALL_DISK_BYID) - 1) == 0)
		return (v_byid(s));
	if (strncmp(s, "/dev/", 5) != 0 ||
	    charset(s, LOWER UPPER DIGIT "/_-", "x", 128) != NULL)
		return ("not a disk");
	return (NULL);
}

/*
 * A repo: a local absolute path or an http(s) URL, no shell metachars.
 * No '#': a plan's line is read as spectrwm read it, and a '#' starts
 * its comment (conf_lex); a repo has no fragment.
 */
static const char *
v_repo(const char *s)
{
	if (s[0] != '/' && strncmp(s, "http://", 7) != 0 &&
	    strncmp(s, "https://", 8) != 0)
		return ("not a URL or a path from /");
	return (charset(s, LOWER UPPER DIGIT "/._~:?@!$&'()*+,;=%-",
	    "a character a URL does not take", 256));
}

/*
 * A serial console, the kernel's console= word: a serial port, not a VT
 * (its name after tty starts with a letter: ttyS0, ttyAMA0, ttyUSB0),
 * then optionally a comma and the speed's digits, with the kernel's
 * parity, bits and flow after them if any (115200, 115200n8r).  With no
 * speed it is the kernel's, 9600.
 */
int
answer_serial(const char *s, struct serial_console *c)
{
	const char	*speed;
	size_t		 port, n;

	if (strncmp(s, "tty", 3) != 0 || s[3] == '\0' ||
	    strchr(LOWER UPPER, s[3]) == NULL ||
	    charset(s, LOWER UPPER DIGIT ",", "x", sizeof(c->port)) != NULL)
		return (-1);
	port = strcspn(s, ",");
	speed = s[port] == ',' ? s + port + 1 : "9600";
	if ((n = strspn(speed, DIGIT)) == 0 || speed[0] == '0')
		return (-1);
	memcpy(c->port, s, port);
	c->port[port] = '\0';
	memcpy(c->speed, speed, n);
	c->speed[n] = '\0';
	speed += n;
	if (*speed != '\0' && strchr("noe", *speed) != NULL)
		speed++;
	if (*speed >= '5' && *speed <= '8')
		speed++;
	if (*speed == 'r')
		speed++;
	return (*speed == '\0' ? 0 : -1);
}

static const char *
v_serial(const char *s)
{
	struct serial_console	c;

	return (answer_serial(s, &c) == 0 ? NULL : "not a serial port such "
	    "as ttyS0,115200");
}

/* A flag: strictly "yes" or "no". */
static const char *
v_yesno(const char *s)
{
	return (strcmp(s, "yes") == 0 || strcmp(s, "no") == 0 ? NULL :
	    "not yes or no");
}

/* tpm: "no", "yes" (the TPM alone), or "password" (the TPM and it). */
static const char *
v_tpm(const char *s)
{
	return (v_yesno(s) == NULL || strcmp(s, "password") == 0 ? NULL :
	    "not no, yes or password");
}

/*
 * swap (a dom0 with worlds): "auto" (RAM at install and a tenth, rounded
 * up to a GiB, at least one),
 * "none", or a size: digits and M or G, 1 to 6 digits, at least
 * INSTALL_SWAP_MIN_MIB.
 */
static const char *
v_swap(const char *s)
{
	size_t	n;

	if (strcmp(s, "auto") == 0 || strcmp(s, "none") == 0)
		return (NULL);
	for (n = 0; s[n] >= '0' && s[n] <= '9'; n++)
		;
	if (n < 1 || n > 6 || s[0] == '0' || (s[n] != 'M' && s[n] != 'G') ||
	    s[n + 1] != '\0')
		return ("not auto, none or a size such as 8G");
	return (s[n] == 'M' && strtoul(s, NULL, 10) < INSTALL_SWAP_MIN_MIB ?
	    "less than " INSTALL_SWAP_MIN_MIB_S "M" : NULL);
}

/* base: "dom0" (the appliance) or "byol" (Void base-system + a userland). */
static const char *
v_base(const char *s)
{
	return (strcmp(s, "dom0") == 0 || strcmp(s, "byol") == 0 ? NULL :
	    "not dom0 or byol");
}

/* At most this many items in a comma list: a world's own packages. */
#define LIST_MAX	32

/*
 * Split buf (modified) at its commas into out[], at most max items.
 * Returns the count, or -1 on an empty item or too many.
 */
static int
list_split(char *buf, char **out, size_t max)
{
	char	*p, *q;
	size_t	 n = 0;

	for (p = buf; p != NULL; p = q) {
		if ((q = strchr(p, ',')) != NULL)
			*q++ = '\0';
		if (*p == '\0' || n >= max)
			return (-1);
		out[n++] = p;
	}
	return ((int)n);
}

/*
 * Why s is no comma list of at most max items, each one item takes, none
 * twice: the one cause, or NULL when it is one.
 */
static const char *
list_why(const char *s, size_t max, validate_fn item)
{
	char		 buf[2048], *it[LIST_MAX];
	const char	*w;
	size_t		 k;
	int		 n, i, j;

	for (k = 1, w = s; (w = strchr(w, ',')) != NULL; w++)
		k++;
	if (k > max) {
		(void)snprintf(why_buf, sizeof(why_buf), "more than %zu given",
		    max);
		return (why_buf);
	}
	if (max > LIST_MAX ||
	    (size_t)snprintf(buf, sizeof(buf), "%s", s) >= sizeof(buf))
		return ("too long");
	if ((n = list_split(buf, it, max)) < 0)
		return (s[0] == '\0' ? "empty" : "an empty item");
	for (i = 0; i < n; i++) {
		if ((w = item(it[i])) != NULL)
			return (w);
		for (j = 0; j < i; j++)
			if (strcmp(it[i], it[j]) == 0) {
				(void)snprintf(why_buf, sizeof(why_buf),
				    "%s given twice", it[i]);
				return (why_buf);
			}
	}
	return (NULL);
}

/* network: "dhcp" or "static". */
static const char *
v_network(const char *s)
{
	return (strcmp(s, "dhcp") == 0 || strcmp(s, "static") == 0 ? NULL :
	    "not dhcp or static");
}

/* A dotted-quad IPv4 address, digits and dots only, into *h (host order). */
static int
ipv4_parse(const char *s, uint32_t *h)
{
	struct in_addr	a;

	if (charset(s, DIGIT ".", "x", 15) != NULL ||
	    inet_pton(AF_INET, s, &a) != 1)
		return (-1);
	*h = ntohl(a.s_addr);
	return (0);
}

/* A unicast host address: not 0/8, loopback, multicast or class E. */
static int
unicast(uint32_t h)
{
	return ((h >> 24) != 0 && (h >> 24) != 127 && (h >> 28) < 14);
}

/*
 * An address a host on the network can be: gateway, name server.  The
 * stick's words for one not an address.
 */
static const char *
v_host(const char *s)
{
	uint32_t	h;

	if (ipv4_parse(s, &h) != 0)
		return ("not an address. Type a.b.c.d");
	return (unicast(h) ? NULL : "not a host's address");
}

/*
 * a.b.c.d/n: a unicast address, n from 8 to 30 with no leading zero, the
 * address a host in its subnet (not the network or broadcast address).
 * *addr (host order) and *mask on success.
 */
static int
cidr_parse(const char *s, uint32_t *addr, uint32_t *mask)
{
	char		 buf[32], *slash, *ep;
	unsigned long	 n;

	if ((size_t)snprintf(buf, sizeof(buf), "%s", s) >= sizeof(buf) ||
	    (slash = strchr(buf, '/')) == NULL)
		return (-1);
	*slash++ = '\0';
	if (ipv4_parse(buf, addr) != 0 || !unicast(*addr) ||
	    charset(slash, DIGIT, "x", 2) != NULL || slash[0] == '0')
		return (-1);
	n = strtoul(slash, &ep, 10);
	if (*ep != '\0' || n < 8 || n > 30)
		return (-1);
	*mask = 0xffffffffU << (32 - n);
	if ((*addr & ~*mask) == 0 || (*addr & ~*mask) == ~*mask)
		return (-1);
	return (0);
}

static const char *
v_cidr(const char *s)
{
	uint32_t	a, m;

	return (cidr_parse(s, &a, &m) == 0 ? NULL : "not an address such as "
	    "192.0.2.20/24");
}

/* dns: one to three name servers. */
static const char *
v_dns(const char *s)
{
	return (list_why(s, 3, v_host));
}

/*
 * The shapes a session may start: a viewer with no network, a browser
 * with its owner's at most and a GPU path the VMs share (design-disposable
 * rules 5 and 7).  Their packages and program are the owner's to change.
 */
static const struct install_shape_def	shape_defs[INSTALL_SHAPES] = {
	{ "viewer",	"shell,documents",	"",		"gvim -f",
	    "none",	NULL },
	{ "browser",	"shell,firefox",	"",		"firefox",
	    "full",	"graphics" },
};

const struct install_shape_def *
answer_shape_def(size_t i)
{
	return (i < INSTALL_SHAPES ? &shape_defs[i] : NULL);
}

/* A shape's name. */
static const char *
v_shape(const char *s)
{
	size_t	i;

	for (i = 0; i < INSTALL_SHAPES; i++)
		if (strcmp(s, shape_defs[i].name) == 0)
			return (NULL);
	return ("not viewer or browser");
}

int
answer_shape_named(const char *s)
{
	return (v_shape(s) == NULL);
}

/* The shapes a session starts: "none", or a comma list of them. */
static const char *
v_disposables(const char *s)
{
	return (strcmp(s, "none") == 0 ? NULL :
	    list_why(s, INSTALL_SHAPES, v_shape));
}

/* A program[] line's command: a word, then plain arguments. */
static const char *
v_command(const char *s)
{
	if (s[0] != '\0' && strchr(LOWER, (unsigned char)s[0]) == NULL)
		return ("must start with a lowercase letter");
	return (charset(s, LOWER UPPER DIGIT " -_./=:,", "letters, digits, "
	    "spaces and - _ . / = : , only", 128));
}

/* A world's name: its images are named for it, so a short, plain word. */
static const char *
v_world_name(const char *s)
{
	/*
	 * Nor the share's group's name, which a session's would shadow,
	 * nor a disposable's, a session of its own (answer_shape_def).
	 */
	if (strcmp(s, "host") == 0 || strcmp(s, SESSION_SHARE_GROUP) == 0 ||
	    v_shape(s) == NULL)
		return ("reserved");
	if (s[0] != '\0' && strchr(LOWER, (unsigned char)s[0]) == NULL)
		return ("must start with a lowercase letter");
	return (charset(s, LOWER DIGIT "-", "lowercase letters, digits and - "
	    "only", 16));
}

/* A world's kind. */
static const char *
v_kind(const char *s)
{
	return (strcmp(s, "ab") == 0 || strcmp(s, "rescue") == 0 ||
	    strcmp(s, "decoy") == 0 ? NULL : "not ab, rescue or decoy");
}

/* A world's usernames: one, or the A and B slots' two. */
static const char *
v_users(const char *s)
{
	return (list_why(s, 2, v_user));
}

/* A world's isolation. */
static const char *
v_isolation(const char *s)
{
	return (strcmp(s, "container") == 0 || strcmp(s, "vm") == 0 ? NULL :
	    "not container or vm");
}

/*
 * The package sets a world (or a byol install) names, and the packages each
 * one is, from the Void repo: the one list.  They will never be exactly
 * right; per-user environments come later.
 */
static const struct {
	const char	*name;
	const char	*packages;	/* space-separated */
} pkgsets[] = {
	{ "firefox",		"firefox" },
	/*
	 * Chromium reads its GPU's PCI ids through libpci, which it opens
	 * by name (ANGLE's SystemInfo_libpci.cpp); Void's chromium does not
	 * depend on pciutils, so without it chrome://gpu shows 0x0000.
	 */
	{ "chromium",		"chromium pciutils" },
	{ "c-development",	"base-devel clang gdb git ctags cscope vim" },
	{ "go-development",	"go gopls delve git vim" },
	/* An agent's: what a coding agent reaches for, without root. */
	{ "agentic",		"python3 python3-pip make gcc nodejs "
	    "github-cli fd git curl jq ripgrep" },
	{ "office",		"libreoffice zathura zathura-pdf-mupdf" },
	/* A viewer's: what a disposable opens a stranger's file with. */
	{ "documents",		"mupdf" },
	{ "rescue",		"cryptsetup device-mapper xfsprogs dosfstools "
	    "e2fsprogs gptfdisk parted nvme-cli smartmontools hdparm ddrescue "
	    "testdisk efibootmgr pv curl" },
	{ "shell",		"binutils vim gvim tmux rsync curl wget git less "
	    "man-pages mdocml file htop lsof strace iputils bind-utils openssh "
	    "jq zip unzip psmisc procps-ng pciutils usbutils tree ripgrep" },
	/*
	 * A VM given a whole NVIDIA GPU: NVIDIA's user side (nvidia, its
	 * kernel side kept out by ROOT_NVIDIA_IGNORE; nvidia-smi and
	 * libcuda are its), nouveau's if that is not the guest kernel's
	 * version, what the compositor links, and nvtop, the card watched
	 * (212 KB; the OpenCL ICD, 83 MB, and the toolkit stay out, a
	 * home's if wanted).
	 */
	{ "nvidia",		"nvidia mesa-vulkan-nouveau linux-firmware-nvidia "
	    "wlroots0.20 fontconfig xkeyboard-config nvtop" },
};

/* The session essentials (install.h): world roots and byol both. */
const char *const	answer_essentials[] = {
	/* a shell, a terminal, a menu, the bus */
	"bash", "loksh", "foot", "wmenu", "dbus",
	/* fonts, and X clients through xwayland */
	"terminus-font", "dejavu-fonts-ttf", "xorg-server-xwayland",
	"xwayland-satellite",
	/* the screenshots MOD+s and MOD+Shift+s spawn */
	"grim",
	/* the clipboard from a shell, wl-copy and wl-paste */
	"wl-clipboard",
	/* JSON from a shell, for scripts */
	"jq",
	/* the software GL runtime apps need, and TLS roots */
	"mesa-dri", "ca-certificates",
	/*
	 * base-container's tar has gzip alone; a .zst, which is what the
	 * world hands around, needs the zstd it execs; xz and bzip2 are its
	 * other two.  And the tools every root is used with before any set
	 * is picked: a fetch with TLS, an editor, a multiplexer, a copy, a
	 * pager.
	 */
	"zstd", "xz", "bzip2", "curl", "vim", "tmux", "rsync", "less",
	NULL
};

static const char *
v_pkgset(const char *s)
{
	size_t	i;

	for (i = 0; i < sizeof(pkgsets) / sizeof(pkgsets[0]); i++)
		if (strcmp(s, pkgsets[i].name) == 0)
			return (NULL);
	(void)snprintf(why_buf, sizeof(why_buf), "no set named %s", s);
	return (why_buf);
}

/* Package sets: a comma list of set names, each once. */
static const char *
v_pkgsets(const char *s)
{
	return (list_why(s, sizeof(pkgsets) / sizeof(pkgsets[0]), v_pkgset));
}

/*
 * A world's session fields, each from its closed menu, never free text: a
 * config the compositor refuses costs both slots.  A container's network,
 * language and process limit (512 is too few for firefox); a VM's network
 * alone, its locale in its image.  The language is the keyboard's
 * (answer_lang), the wizard asks none.  The network is what the session
 * reaches: guest, the default, the internet alone; lan, the LAN alone; full,
 * both; none, 127.0.0.1 alone.  Where it comes from is the kind's: the switch
 * the net VM routes for an A/B world (net_uplink = auto).  A dom0 with
 * no network has none alone on its menu.
 */
const char *const	answer_langs[] = { "C.UTF-8", "en_US.UTF-8",
    "en_GB.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8", "es_ES.UTF-8",
    "it_IT.UTF-8", "nl_NL.UTF-8", "pt_PT.UTF-8", "sv_SE.UTF-8",
    "nb_NO.UTF-8", "da_DK.UTF-8", "fi_FI.UTF-8", "fr_BE.UTF-8",
    "de_CH.UTF-8", "pt_BR.UTF-8", NULL };
/*
 * What a keyboard layout gives, one question for all: each compiled
 * layout's (SWM_KEYMAPS) own UTF-8 locale, be's fr_BE; us's, and any
 * other, C.UTF-8, each on answer_langs, which fill generates; and its
 * console's map, kbd's, which test_keys_layout holds to the layout's
 * keys (lib/libkeys/keys_layout.h).
 */
static const char *const	kbd_langs[][3] = {
	{ "us", "C.UTF-8", "us" },
	{ "gb", "en_GB.UTF-8", "uk" }, { "de", "de_DE.UTF-8", "de-latin1" },
	{ "fr", "fr_FR.UTF-8", "fr-latin1" }, { "es", "es_ES.UTF-8", "es" },
	{ "it", "it_IT.UTF-8", "it" }, { "nl", "nl_NL.UTF-8", "nl" },
	{ "pt", "pt_PT.UTF-8", "pt-latin1" },
	{ "se", "sv_SE.UTF-8", "sv-latin1" },
	{ "no", "nb_NO.UTF-8", "no-latin1" },
	{ "dk", "da_DK.UTF-8", "dk-latin1" }, { "fi", "fi_FI.UTF-8", "fi" },
	{ "be", "fr_BE.UTF-8", "be-latin1" },
	{ "ch", "de_CH.UTF-8", "de_CH-latin1" },
	{ "br", "pt_BR.UTF-8", "br-abnt2" },
};
static const char *const	net_menu[] = { "guest", "lan", "full", "none",
    NULL };
static const char *const	net_none[] = { "none", NULL };
static const char *const	pids[] = { "4096", "8192", "16384", NULL };
const char *const	answer_gpu_menu[] = { "none", "graphics", "compute",
    NULL };
static const struct world_menu	menus[] = {
	{ "world_net", "Network?", 0, "guest", net_menu, net_none },
	{ "world_net", "Network?", 1, "guest", net_menu, net_none },
	{ "world_lang", "Language?", 0, "C.UTF-8", answer_langs, answer_langs },
	{ "world_pids_max", "Process limit?", 0, "8192", pids, pids },
};

#define NMENUS	(sizeof(menus) / sizeof(menus[0]))

/*
 * The first layout of keyboard's language (kbd_langs): its name up to a
 * variant or the next layout, de of de+nodeadkeys.
 */
const char *
answer_lang(const char *keyboard)
{
	size_t	i, n = strcspn(keyboard, ",+-_");

	for (i = 0; i < sizeof(kbd_langs) / sizeof(kbd_langs[0]); i++)
		if (strlen(kbd_langs[i][0]) == n &&
		    strncmp(keyboard, kbd_langs[i][0], n) == 0)
			return (kbd_langs[i][1]);
	return ("C.UTF-8");
}

const char *
answer_console(const char *keyboard)
{
	size_t	i;

	/* Only one the boot reads: an entry the table has not is none. */
	if (keys_layout_find(keyboard, strlen(keyboard)) == NULL)
		return (NULL);
	for (i = 0; i < sizeof(kbd_langs) / sizeof(kbd_langs[0]); i++)
		if (strcmp(keyboard, kbd_langs[i][0]) == 0)
			return (kbd_langs[i][2]);
	return (NULL);
}

const char *
answer_layout(size_t i)
{
	return (i < sizeof(kbd_langs) / sizeof(kbd_langs[0]) ? kbd_langs[i][0] :
	    NULL);
}

const struct world_menu *
world_menu(size_t i)
{
	return (i < NMENUS ? &menus[i] : NULL);
}

static int
on_menu(const char *const *m, const char *s)
{
	for (; *m != NULL; m++)
		if (strcmp(*m, s) == 0)
			return (1);
	return (0);
}

/* A held GPU's ask, world_gpu's and world_session_gpu's. */
static const char *
v_gpu(const char *s)
{
	return (on_menu(answer_gpu_menu, s) ? NULL :
	    "not none, graphics or compute");
}

/* A session field: a word on a menu; on its kind's, world_shape. */
static const char *
v_menu(const char *s)
{
	size_t	i;

	for (i = 0; i < NMENUS; i++)
		if (on_menu(menus[i].v, s))
			return (NULL);
	return ("on no menu");
}

/*
 * The workspaces s names, a mask; 0 when it names none, *why the one
 * cause.
 */
static unsigned int
ws_parse(const char *s, const char **why)
{
	char		 buf[64], *it[INSTALL_WS_MAX], *ep;
	unsigned long	 lo, hi;
	unsigned int	 m = 0, b = 0;
	int		 n, i;

	*why = "not like 3-5 or 4,6";
	if ((size_t)snprintf(buf, sizeof(buf), "%s", s) >= sizeof(buf) ||
	    (n = list_split(buf, it, INSTALL_WS_MAX)) < 0)
		return (0);
	for (i = 0; i < n; i++, m |= b) {
		/* Digits, or digits, '-' and digits: "3-" is none. */
		if (it[i][0] < '0' || it[i][0] > '9')
			return (0);
		lo = strtoul(it[i], &ep, 10);
		hi = lo;
		if (*ep == '-') {
			if (ep[1] < '0' || ep[1] > '9')
				return (0);
			hi = strtoul(ep + 1, &ep, 10);
		}
		if (charset(it[i], DIGIT "-", "x", 5) != NULL || *ep != '\0')
			return (0);
		if (lo < 1 || hi > INSTALL_WS_MAX) {
			(void)snprintf(why_buf, sizeof(why_buf), "workspaces "
			    "are 1 to %d", INSTALL_WS_MAX);
			*why = why_buf;
			return (0);
		}
		if (hi < lo) {
			*why = "a range goes from low to high";
			return (0);
		}
		if ((m & (b = (2U << (hi - 1)) - (1U << (lo - 1)))) != 0) {
			*why = "a workspace given twice";
			return (0);
		}
	}
	*why = NULL;
	return (m);
}

unsigned int
answer_ws(const char *s)
{
	const char	*why;

	return (ws_parse(s, &why));
}

const char *
answer_ws_room(unsigned int ws, unsigned int used, const char *owner)
{
	if ((ws & used) != 0)
		return ("taken");
	if ((ws | used) == (1U << INSTALL_WS_MAX) - 1) {
		(void)snprintf(why_buf, sizeof(why_buf), "leaves no workspace "
		    "for %s", owner);
		return (why_buf);
	}
	return (NULL);
}

static const char *
v_ws(const char *s)
{
	const char	*why;

	(void)ws_parse(s, &why);
	return (why);
}

const char *
answer_pkgset(size_t i)
{
	return (i < sizeof(pkgsets) / sizeof(pkgsets[0]) ? pkgsets[i].name :
	    NULL);
}

const char *
answer_pkgset_packages(const char *name)
{
	size_t	i;

	for (i = 0; i < sizeof(pkgsets) / sizeof(pkgsets[0]); i++)
		if (strcmp(name, pkgsets[i].name) == 0)
			return (pkgsets[i].packages);
	return (NULL);
}

/*
 * A Void package name, xbps's rule: letters, digits and ._+-, starting
 * with a letter or digit; 32 of them fit list_why's buffer.
 */
static const char *
v_pkgname(const char *s)
{
	if (s[0] != '\0' && strchr(LOWER UPPER DIGIT, (unsigned char)s[0]) ==
	    NULL)
		return ("must start with a letter or a digit");
	return (charset(s, LOWER UPPER DIGIT "._+-", "letters, digits and "
	    ". _ + - only", 63));
}

/* A world's own packages: none (empty), or a comma list, each once. */
static const char *
v_apps(const char *s)
{
	return (s[0] == '\0' ? NULL : list_why(s, LIST_MAX, v_pkgname));
}

int
answer_has_set(const char *sets, const char *set)
{
	const char	*p;
	size_t		 n = strlen(set);

	for (p = sets; (p = strstr(p, set)) != NULL; p += n)
		if ((p == sets || p[-1] == ',') && (p[n] == '\0' ||
		    p[n] == ','))
			return (1);
	return (0);
}

int
answer_world_backup(const struct install_answer *ans,
    const struct install_world *w)
{
	return (ans->backup_disk != NULL && strcmp(w->kind, "ab") == 0 &&
	    strcmp(w->isolation, "container") == 0);
}

int
answer_world_shares(const struct install_answer *ans,
    const struct install_world *w)
{
	size_t	i;

	if (strcmp(w->share, "yes") == 0)
		return (1);
	for (i = 0; i < ans->nvm; i++)
		if (strcmp(ans->vm[i].world, w->name) == 0 &&
		    strcmp(ans->vm[i].share, "yes") == 0)
			return (1);
	return (0);
}

/* n lowercase hex digits at s. */
static int
hexn(const char *s, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (!((s[i] >= '0' && s[i] <= '9') ||
		    (s[i] >= 'a' && s[i] <= 'f')))
			return (0);
	return (1);
}

/* A PCI address as sysfs names one, lowercase: dddd:bb:dd.f, f 0-7. */
static const char *
v_pciaddr(const char *s)
{
	return (strlen(s) == 12 && hexn(s, 4) && s[4] == ':' &&
	    hexn(s + 5, 2) && s[7] == ':' && hexn(s + 8, 2) && s[10] == '.' &&
	    s[11] >= '0' && s[11] <= '7' ? NULL : "not a PCI address");
}

/* nic_allow's: vendor:device:subvendor:subdevice, four hex each. */
static const char *
v_nicids(const char *s)
{
	return (strlen(s) == 19 && hexn(s, 4) && s[4] == ':' &&
	    hexn(s + 5, 4) && s[9] == ':' && hexn(s + 10, 4) &&
	    s[14] == ':' && hexn(s + 15, 4) ? NULL : "not vvvv:dddd:ssss:ssss");
}

/* rom_approve's: the ROM's sha256, 64 lowercase hex. */
static const char *
v_sha256(const char *s)
{
	return (strlen(s) == 64 && hexn(s, 64) ? NULL : "not sha256 (64 hex)");
}

/*
 * The schema: a key name, the offset of the char* field it fills,
 * whether it is required, and how its value is validated.  A table, not
 * a chain, so adding a key is one line.
 */
struct field {
	const char	*name;
	size_t		 off;
	int		 required;
	validate_fn	 validate;
};

static const struct field fields[] = {
	{ "base",		offsetof(struct install_answer, base),		0, v_base },
	{ "keyboard",		offsetof(struct install_answer, keyboard),	1, v_keyboard },
	{ "disk",		offsetof(struct install_answer, disk),		1, v_disk },
	{ "erase",		offsetof(struct install_answer, erase),		0, v_yesno },
	{ "unattended",		offsetof(struct install_answer, unattended),	0, v_yesno },
	/* hostname is advanced/defaulted; user+password_hash are byol-only
	 * (dom0 has no login user).  Their conditional requirement is enforced
	 * after the table walk, not here. */
	{ "hostname",		offsetof(struct install_answer, hostname),	0, v_hostname },
	{ "user",		offsetof(struct install_answer, user),		0, v_user },
	{ "password_hash",	offsetof(struct install_answer, password_hash),	0, v_hash },
	{ "timezone",		offsetof(struct install_answer, timezone),	1, v_timezone },
	{ "repo",		offsetof(struct install_answer, repo),		0, v_repo },
	{ "serial_console",	offsetof(struct install_answer, serial_console),0, v_serial },
	{ "peers",		offsetof(struct install_answer, peers),		0, v_yesno },
	{ "wifi_ssid",		offsetof(struct install_answer, wifi_ssid),	0, v_ssid },
	{ "wifi_psk",		offsetof(struct install_answer, wifi_psk),	0, v_psk },
	/* The network: dhcp, or static with the three below (checked after
	 * the walk). */
	{ "network",		offsetof(struct install_answer, network),	0, v_network },
	{ "address",		offsetof(struct install_answer, address),	0, v_cidr },
	{ "gateway",		offsetof(struct install_answer, gateway),	0, v_host },
	{ "dns",		offsetof(struct install_answer, dns),		0, v_dns },
	{ "allow_hotplug",	offsetof(struct install_answer, allow_hotplug),	0, v_yesno },
	{ "dev_vm",		offsetof(struct install_answer, dev_vm),	0, v_yesno },
	{ "points",		offsetof(struct install_answer, points),	0, v_yesno },
	{ "backup_disk",	offsetof(struct install_answer, backup_disk),	0, v_byid },
	{ "swap",		offsetof(struct install_answer, swap),		0, v_swap },
	{ "swap_fill",		offsetof(struct install_answer, swap_fill),	0, v_yesno },
	{ "dark",		offsetof(struct install_answer, dark),		0, v_yesno },
	{ "tpm",		offsetof(struct install_answer, tpm),		0, v_tpm },
	{ "restore",		offsetof(struct install_answer, restore),	0, v_restore },
	{ "restore_hour",	offsetof(struct install_answer, restore_hour),	0, v_hour },
	/* byol's package sets; a dom0 world names its own (world_packages). */
	{ "packages",		offsetof(struct install_answer, packages),	0, v_pkgsets },
};

#define NFIELDS	(sizeof(fields) / sizeof(fields[0]))

/*
 * The world keys: each takes the world's name as its selector, and fills
 * a field of that world -- world[ab] = ab, world_users[ab] = marco,marcob.
 * The keys of one world may come in any order; the world is made at its
 * first key, and must have been given a kind by the end.
 */
static const struct field world_fields[] = {
	{ "world",		offsetof(struct install_world, kind),		1, v_kind },
	{ "world_users",	offsetof(struct install_world, users),		1, v_users },
	{ "world_isolation",	offsetof(struct install_world, isolation),	0, v_isolation },
	{ "world_packages",	offsetof(struct install_world, packages),	0, v_pkgsets },
	{ "world_apps",		offsetof(struct install_world, apps),		0, v_apps },
	{ "world_net",		offsetof(struct install_world, net),		0, v_menu },
	{ "world_lang",		offsetof(struct install_world, lang),		0, v_menu },
	{ "world_pids_max",	offsetof(struct install_world, pids_max),	0, v_menu },
	{ "world_share",	offsetof(struct install_world, share),		0, v_yesno },
	{ "world_gpu",		offsetof(struct install_world, gpu),		0, v_gpu },
	{ "world_disposables",	offsetof(struct install_world, disposables),	0, v_disposables },
};

#define NWORLD_FIELDS	(sizeof(world_fields) / sizeof(world_fields[0]))

/* A VM session's keys: its name the selector. */
static const struct field session_fields[] = {
	{ "world_session",	offsetof(struct install_session, world),	1, v_world_name },
	{ "world_session_ws",	offsetof(struct install_session, ws),		1, v_ws },
	{ "world_session_net",	offsetof(struct install_session, net),		0, v_menu },
	{ "world_session_kind",	offsetof(struct install_session, kind),		0, v_isolation },
	{ "world_session_packages", offsetof(struct install_session, packages), 0, v_pkgsets },
	{ "world_session_apps",	offsetof(struct install_session, apps),		0, v_apps },
	{ "world_session_share", offsetof(struct install_session, share),	0, v_yesno },
	{ "world_session_gpu",	offsetof(struct install_session, gpu),		0, v_gpu },
	{ "world_session_disposables", offsetof(struct install_session, disposables), 0, v_disposables },
};

#define NSESSION_FIELDS	(sizeof(session_fields) / sizeof(session_fields[0]))
#define NSESSIONS	(INSTALL_WORLDS_MAX * INSTALL_SESSIONS_MAX)

/*
 * byol's sessions: a world session's fields less its world and its GPU,
 * named for what they are on a byol, which has no world; session[s] its
 * kind.  answer_free frees them by session_fields, which holds them all.
 */
static const struct field byol_session_fields[] = {
	{ "session",		offsetof(struct install_session, kind),		1, v_isolation },
	{ "session_ws",		offsetof(struct install_session, ws),		1, v_ws },
	{ "session_net",	offsetof(struct install_session, net),		0, v_menu },
	{ "session_packages",	offsetof(struct install_session, packages),	0, v_pkgsets },
	{ "session_apps",	offsetof(struct install_session, apps),		0, v_apps },
	{ "session_share",	offsetof(struct install_session, share),	0, v_yesno },
	{ "session_disposables", offsetof(struct install_session, disposables), 0, v_disposables },
};

#define NBYOL_SESSION_FIELDS \
	(sizeof(byol_session_fields) / sizeof(byol_session_fields[0]))

/* A shape's keys: its name the selector. */
static const struct field shape_fields[] = {
	{ "shape_packages",	offsetof(struct install_shape, packages),	0, v_pkgsets },
	{ "shape_apps",		offsetof(struct install_shape, apps),		0, v_apps },
	{ "shape_program",	offsetof(struct install_shape, program),	0, v_command },
};

#define NSHAPE_FIELDS	(sizeof(shape_fields) / sizeof(shape_fields[0]))

static const struct field *
field_in(const struct field *tab, size_t n, const char *name)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (strcmp(tab[i].name, name) == 0)
			return (&tab[i]);
	return (NULL);
}

/* The field of name, in whichever table has it; NULL none does. */
static const struct field *
field_any(const char *name)
{
	const struct field	*f;

	if ((f = field_in(fields, NFIELDS, name)) == NULL &&
	    (f = field_in(world_fields, NWORLD_FIELDS, name)) == NULL &&
	    (f = field_in(session_fields, NSESSION_FIELDS, name)) == NULL &&
	    (f = field_in(byol_session_fields, NBYOL_SESSION_FIELDS,
	    name)) == NULL)
		f = field_in(shape_fields, NSHAPE_FIELDS, name);
	return (f);
}

const char *
answer_why(const char *key, const char *value)
{
	const struct field	*f;

	if (strcmp(key, "nic_allow") == 0)
		return (v_nicids(value));
	if (strcmp(key, "rom_approve") == 0)
		return (v_sha256(value));
	if ((f = field_any(key)) == NULL)
		return ("unknown key");
	return (f->validate(value));
}

static char **
field_slot(void *base, const struct field *f)
{
	return ((char **)(void *)((char *)base + f->off));
}

/* The world or session `name` of the *n in v, made if absent; NULL: full. */
static void *
named_get(void *v, size_t sz, size_t *n, size_t max, const char *name)
{
	char	**p;
	size_t	  i;

	for (i = 0; i < *n; i++) {
		p = (char **)(void *)((char *)v + i * sz);
		if (strcmp(*p, name) == 0)
			return (p);
	}
	if (*n >= max)
		return (NULL);
	p = (char **)(void *)((char *)v + (*n)++ * sz);
	if ((*p = strdup(name)) == NULL)
		err(1, "strdup");
	return (p);
}

int
answer_valid(const char *key, const char *value)
{
	return (answer_why(key, value) == NULL);
}

/*
 * Called by conf_lex the moment the key is read.  A cleartext `password'
 * key is refused by name -- the answer file is replayed across a fleet,
 * so a secret in the clear is a footgun and the only password key is the
 * hash.  Any key not in the schema is refused here, ahead of grammar
 * checks, the same ordering the compositor's parser uses.
 */
static int
answer_known(const char *name, void *arg, char **emsg)
{
	(void)arg;

	if (strcmp(name, "password") == 0) {
		if (asprintf(emsg, "plaintext password not allowed; hash it "
		    "into password_hash") == -1)
			*emsg = NULL;
		return (-1);
	}
	/* Gone: byol, as a dom0, is always encrypted. */
	if (strcmp(name, "encrypt") == 0) {
		if (asprintf(emsg, "encrypt: byol and dom0 are always "
		    "encrypted") == -1)
			*emsg = NULL;
		return (-1);
	}
	if (field_any(name) == NULL && strcmp(name, "nic_allow") != 0 &&
	    strcmp(name, "rom_approve") != 0) {
		if (asprintf(emsg, "unknown key: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	return (0);
}

/*
 * A device approved at install: nic_allow[<addr>] = <ids> or
 * rom_approve[<addr>] = <sha256>, one an address, INSTALL_DEVS_MAX each.
 */
static int
answer_dev(struct install_answer *ans, const char *name, const char *selector,
    const char *value, char **emsg)
{
	struct install_dev	*d;
	const char		*why;
	size_t			*n, i;
	int			 nic = strcmp(name, "nic_allow") == 0, r;

	d = nic ? ans->nic_allow : ans->rom_approve;
	n = nic ? &ans->nnic_allow : &ans->nrom_approve;
	if (selector == NULL || v_pciaddr(selector) != NULL)
		r = asprintf(emsg, "%s: needs PCI address, %s[dddd:bb:dd.f]",
		    name, name);
	else if ((why = answer_why(name, value)) != NULL)
		r = asprintf(emsg, "%s[%s]: %s", name, selector, why);
	else {
		for (i = 0; i < *n && strcmp(d[i].addr, selector) != 0; i++)
			;
		if (i < *n)
			r = asprintf(emsg, "duplicate key: %s[%s]", name,
			    selector);
		else if (*n == INSTALL_DEVS_MAX)
			r = asprintf(emsg, "%s: more than %d", name,
			    INSTALL_DEVS_MAX);
		else {
			if ((d[*n].addr = strdup(selector)) == NULL ||
			    (d[*n].value = strdup(value)) == NULL)
				err(1, "strdup");
			(*n)++;
			return (0);
		}
	}
	if (r == -1)
		*emsg = NULL;
	return (-1);
}

static int
answer_apply(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct install_answer	*ans = arg;
	const struct field	*f;
	const char		*why;
	char			**slot;
	void			*w;

	if (op != CONF_ASOP_BASIC) {
		if (asprintf(emsg, "%s: only '=' is allowed", name) == -1)
			*emsg = NULL;
		return (-1);
	}

	if (strcmp(name, "nic_allow") == 0 || strcmp(name, "rom_approve") == 0)
		return (answer_dev(ans, name, selector, value, emsg));
	if ((f = field_in(fields, NFIELDS, name)) != NULL) {
		/* A flat key: no selector. */
		if (selector != NULL) {
			if (asprintf(emsg, "%s: no [selector] here",
			    name) == -1)
				*emsg = NULL;
			return (-1);
		}
		slot = field_slot(ans, f);
	} else if ((f = field_in(shape_fields, NSHAPE_FIELDS, name)) != NULL) {
		/* A shape's key: the selector one of the shapes. */
		if (selector == NULL || v_shape(selector) != NULL) {
			if (asprintf(emsg, "%s: needs shape, %s[viewer] or "
			    "%s[browser]", name, name, name) == -1)
				*emsg = NULL;
			return (-1);
		}
		w = named_get(ans->shape, sizeof(ans->shape[0]), &ans->nshape,
		    INSTALL_SHAPES, selector);
		slot = field_slot(w, f);
	} else {
		/*
		 * A world's key, a world session's or a byol session's: the
		 * selector is its name (answer_known passed the key).
		 */
		if (selector == NULL || v_world_name(selector) != NULL) {
			if (asprintf(emsg, "%s: needs name, "
			    "%s[name]", name, name) == -1)
				*emsg = NULL;
			return (-1);
		}
		if ((f = field_in(world_fields, NWORLD_FIELDS, name)) != NULL)
			w = named_get(ans->world, sizeof(ans->world[0]),
			    &ans->nworld, INSTALL_WORLDS_MAX, selector);
		else if ((f = field_in(session_fields, NSESSION_FIELDS,
		    name)) != NULL)
			w = named_get(ans->vm, sizeof(ans->vm[0]), &ans->nvm,
			    NSESSIONS, selector);
		else {
			f = field_in(byol_session_fields, NBYOL_SESSION_FIELDS,
			    name);
			w = named_get(ans->session, sizeof(ans->session[0]),
			    &ans->nsession, INSTALL_BYOL_SESSIONS_MAX,
			    selector);
		}
		if (w == NULL) {
			if (asprintf(emsg, "more than %d worlds, %d world "
			    "sessions or %d byol sessions", INSTALL_WORLDS_MAX,
			    NSESSIONS, INSTALL_BYOL_SESSIONS_MAX) == -1)
				*emsg = NULL;
			return (-1);
		}
		slot = field_slot(w, f);
	}

	if (*slot != NULL) {
		if (asprintf(emsg, "duplicate key: %s%s%s%s", name,
		    selector != NULL ? "[" : "",
		    selector != NULL ? selector : "",
		    selector != NULL ? "]" : "") == -1)
			*emsg = NULL;
		return (-1);
	}

	/* The wall: an out-of-allowlist value never reaches a root command. */
	if ((why = f->validate(value)) != NULL) {
		int	r;

		r = asprintf(emsg, "%s: %s", name, why);
		if (r == -1)
			*emsg = NULL;
		return (-1);
	}

	if ((*slot = strdup(value)) == NULL)
		err(1, "strdup");
	return (0);
}

/* Set *slot to def when it is unset. */
static void
answer_default(char **slot, const char *def)
{
	if (*slot == NULL && (*slot = strdup(def)) == NULL)
		err(1, "strdup");
}

/*
 * One world's shape: its kind and users, its isolation, its session
 * fields (dhcp: the dom0 has a network; lang the keyboard's language,
 * world_lang's default).  -1: why, printed.
 */
static int
world_shape(const char *path, struct install_world *w, int dhcp,
    const char *lang)
{
	const struct world_menu	*m;
	const char		*def, *net_def;
	char			 buf[128], *u[2], **s;
	int			 nu, decoy, rescue, vm;
	size_t			 j;

	for (j = 0; j < NWORLD_FIELDS; j++) {
		if (world_fields[j].required &&
		    *field_slot(w, &world_fields[j]) == NULL) {
			warnx("%s: world %s: missing %s[%s]", path, w->name,
			    world_fields[j].name, w->name);
			return (-1);
		}
	}
	decoy = strcmp(w->kind, "decoy") == 0;
	rescue = strcmp(w->kind, "rescue") == 0;
	/* v_users held it to two plain names: it fits. */
	(void)snprintf(buf, sizeof(buf), "%s", w->users);
	nu = list_split(buf, u, 2);
	if (nu != (strcmp(w->kind, "ab") == 0 ? 2 : 1)) {
		warnx("%s: world %s: A/B world has two users, %s world "
		    "one", path, w->name, w->kind);
		return (-1);
	}
	if (decoy && w->isolation != NULL && strcmp(w->isolation, "vm") != 0) {
		warnx("%s: world %s: decoy is always vm", path, w->name);
		return (-1);
	}
	answer_default(&w->isolation, decoy ? "vm" : "container");
	answer_default(&w->packages, rescue ? "shell,rescue" : "shell");
	answer_default(&w->apps, "");
	/*
	 * Its own session in its share: an A/B world's, never another's;
	 * each session asked, none by default.
	 */
	answer_default(&w->share, "no");
	if (strcmp(w->kind, "ab") != 0 && strcmp(w->share, "yes") == 0) {
		warnx("%s: world %s: share is A/B world's", path,
		    w->name);
		return (-1);
	}
	answer_default(&w->gpu, "none");
	/* An A/B world's own session starts disposables: no rescue's. */
	answer_default(&w->disposables, "none");
	if (strcmp(w->disposables, "none") != 0 && strcmp(w->kind, "ab") != 0) {
		warnx("%s: world %s: disposables are A/B world's", path,
		    w->name);
		return (-1);
	}
	if (strcmp(w->gpu, "none") != 0 && (strcmp(w->kind, "ab") != 0 ||
	    strcmp(w->isolation, "vm") != 0)) {
		warnx("%s: world %s: held GPU is A/B world's VM's", path,
		    w->name);
		return (-1);
	}
	/* Rescue is root in a container, with every repair tool. */
	if (rescue && (strcmp(w->isolation, "container") != 0 ||
	    !answer_has_set(w->packages, "rescue"))) {
		warnx("%s: world %s: rescue world is container with "
		    "rescue package set", path, w->name);
		return (-1);
	}
	/*
	 * Each session field on its kind's menu, the one with no network on
	 * a dom0 with none (a VM has no NIC); none on rescue, whose session
	 * is pinned (session_rescue_ok: the dom0's network), nor on a
	 * decoy, always guest, "something that seemingly works".  Not
	 * given: the default; with no network, or on rescue, the no-network
	 * menu's.
	 */
	vm = strcmp(w->isolation, "vm") == 0;
	for (j = 0; j < NWORLD_FIELDS; j++) {
		if (world_fields[j].validate != v_menu)
			continue;
		s = field_slot(w, &world_fields[j]);
		for (m = menus; m < menus + NMENUS; m++)
			if (strcmp(m->key, world_fields[j].name) == 0 &&
			    m->vm == vm)
				break;
		if (*s != NULL && (rescue || decoy || m == menus + NMENUS ||
		    !on_menu(dhcp ? m->v : m->nonet, *s))) {
			warnx("%s: world %s: %s = %s: not on %s world's "
			    "menu%s", path, w->name, world_fields[j].name, *s,
			    rescue ? "rescue" : decoy ? "decoy" : vm ? "vm" :
			    "container", dhcp ? "" : " (dom0 with no "
			    "network)");
			return (-1);
		}
		if (m < menus + NMENUS) {
			def = strcmp(m->key, "world_lang") == 0 ? lang : m->def;
			net_def = (dhcp && !rescue) ||
			    on_menu(m->nonet, def) ? def : m->nonet[0];
			answer_default(s, net_def);
		}
	}
	return (0);
}

/*
 * The VM sessions: of an A/B world, named as no world is, workspaces of
 * their own and one left to it, INSTALL_SESSIONS_MAX a world; a VM's net;
 * its packages its world's when not given.
 */
static int
answer_sessions(const char *path, struct install_answer *ans, int dhcp)
{
	struct install_session	*s;
	unsigned int		 used[INSTALL_WORLDS_MAX] = { 0 }, m = 0;
	size_t			 n[INSTALL_WORLDS_MAX] = { 0 }, j, w;
	int			 bad;

	for (s = ans->vm; s < ans->vm + ans->nvm; s++) {
		/* A container session: its own root and home, a world's net. */
		answer_default(&s->kind, "vm");
		bad = s->world == NULL || s->ws == NULL || (s->net != NULL &&
		    !on_menu(dhcp ? net_menu : net_none, s->net));
		for (j = 0, w = ans->nworld; !bad && j < ans->nworld; j++) {
			bad = strcmp(ans->world[j].name, s->name) == 0;
			if (strcmp(ans->world[j].name, s->world) == 0)
				w = j;
		}
		if (bad || w == ans->nworld ||
		    strcmp(ans->world[w].kind, "ab") != 0 ||
		    (used[w] & (m = answer_ws(s->ws))) != 0 ||
		    (used[w] | m) == (1U << INSTALL_WS_MAX) - 1 ||
		    ++n[w] > INSTALL_SESSIONS_MAX) {
			warnx("%s: session %s: of A/B world, workspaces "
			    "own, one left to it, %d world, named as no "
			    "world, network only with dom0's", path,
			    s->name, INSTALL_SESSIONS_MAX);
			return (-1);
		}
		used[w] |= m;
		answer_default(&s->net, dhcp ? "guest" : "none");
		/* Its packages: not given, its world's. */
		answer_default(&s->packages, ans->world[w].packages);
		answer_default(&s->apps, ans->world[w].apps);
		answer_default(&s->share, "no");
		answer_default(&s->gpu, "none");
		answer_default(&s->disposables, "none");
		if (strcmp(s->gpu, "none") != 0 &&
		    strcmp(s->kind, "vm") != 0) {
			warnx("%s: session %s: held GPU is VM's", path,
			    s->name);
			return (-1);
		}
	}
	return (0);
}

/*
 * byol's sessions: workspaces of their own and one left to the host; the
 * network on the menu (none alone with no network); a root of the sets
 * asked, shell when not, never a rescue root: byol is its own rescue.
 */
static int
answer_byol_sessions(const char *path, struct install_answer *ans, int dhcp)
{
	struct install_session	*s;
	unsigned int		 used = 0, m;

	for (s = ans->session; s < ans->session + ans->nsession; s++) {
		if (s->kind == NULL || s->ws == NULL) {
			warnx("%s: session %s: missing session[%s] or "
			    "session_ws[%s]", path, s->name, s->name, s->name);
			return (-1);
		}
		m = answer_ws(s->ws);
		if ((used & m) != 0 ||
		    (used | m) == (1U << INSTALL_WS_MAX) - 1) {
			warnx("%s: session %s: workspaces private, and "
			    "host keeps one", path, s->name);
			return (-1);
		}
		used |= m;
		if (s->net != NULL && !on_menu(dhcp ? net_menu : net_none,
		    s->net)) {
			warnx("%s: session %s: session_net = %s: not on "
			    "menu%s", path, s->name, s->net, dhcp ? "" :
			    " (no network)");
			return (-1);
		}
		answer_default(&s->net, dhcp ? "guest" : "none");
		answer_default(&s->packages, "shell");
		if (answer_has_set(s->packages, "rescue")) {
			warnx("%s: session %s: rescue set is byol's own "
			    "root's", path, s->name);
			return (-1);
		}
		answer_default(&s->apps, "");
		answer_default(&s->share, "no");
		answer_default(&s->disposables, "none");
		/* Its uid's account on the host is its name (plan.c). */
		if (ans->user != NULL && strcmp(s->name, ans->user) == 0) {
			warnx("%s: session %s: the login user's name", path,
			    s->name);
			return (-1);
		}
		if (account_free(s->name) != 0) {
			warnx("%s: session %s: a system account's name", path,
			    s->name);
			return (-1);
		}
	}
	return (0);
}

/*
 * The worlds, whole: each world's shape; one A/B world at least, one
 * rescue and one decoy at most; no username in two slots -- the username
 * is what picks the world at the boot prompt.  -1 with the reason on
 * stderr.
 */
static int
answer_worlds(const char *path, struct install_answer *ans)
{
	char		 buf[INSTALL_WORLDS_MAX][128];
	char		*u[INSTALL_WORLDS_MAX * 2];
	size_t		 i, j, nab = 0, nrescue = 0, ndecoy = 0, nu = 0;
	int		 n;

	for (i = 0; i < ans->nworld; i++) {
		if (world_shape(path, &ans->world[i],
		    strcmp(ans->network, "dhcp") == 0,
		    answer_lang(ans->keyboard)) != 0)
			return (-1);
		if (strcmp(ans->world[i].kind, "ab") == 0)
			nab++;
		else if (strcmp(ans->world[i].kind, "rescue") == 0)
			nrescue++;
		else
			ndecoy++;
		(void)snprintf(buf[i], sizeof(buf[i]), "%s",
		    ans->world[i].users);
		n = list_split(buf[i], u + nu, 2);	/* checked: 1 or 2 */
		nu += (size_t)n;
	}
	for (i = 0; i < nu; i++)
		for (j = 0; j < i; j++)
			if (strcmp(u[i], u[j]) == 0) {
				warnx("%s: user %s is in two slots; username "
				    "picks one world", path, u[i]);
				return (-1);
			}
	if (nab < 1 || nrescue > 1 || ndecoy > 1) {
		warnx("%s: worlds are one or more A/B, at most one rescue "
		    "and at most one decoy", path);
		return (-1);
	}
	return (answer_sessions(path, ans, strcmp(ans->network, "dhcp") == 0));
}

/*
 * Is gateway another host on address's subnet: not the address, not the
 * network or the broadcast address?
 */
static int
gateway_ok(const char *address, const char *gateway)
{
	uint32_t	a, m, g;

	return (cidr_parse(address, &a, &m) == 0 && v_host(gateway) == NULL &&
	    ipv4_parse(gateway, &g) == 0 && (a & m) == (g & m) && a != g &&
	    (g & ~m) != 0 && (g & ~m) != ~m);
}

int
answer_valid_gateway(const char *address, const char *gateway)
{
	return (gateway_ok(address, gateway));
}

int
answer_valid_world_name(const char *s)
{
	return (v_world_name(s) == NULL);
}

/*
 * The network: dhcp takes no address; static takes all three, the
 * gateway another host on the address's subnet.
 */
static int
answer_network(const char *path, struct install_answer *ans)
{
	int	st;

	answer_default(&ans->network, "dhcp");
	st = strcmp(ans->network, "static") == 0;
	if (!st && (ans->address != NULL || ans->gateway != NULL ||
	    ans->dns != NULL)) {
		warnx("%s: address, gateway and dns are for network = static",
		    path);
		return (-1);
	}
	if (!st)
		return (0);
	if (ans->address == NULL || ans->gateway == NULL || ans->dns == NULL) {
		warnx("%s: network = static needs address, gateway and dns",
		    path);
		return (-1);
	}
	if (!gateway_ok(ans->address, ans->gateway)) {
		warnx("%s: gateway is not another host on %s", path,
		    ans->address);
		return (-1);
	}
	return (0);
}

/*
 * The backup disk: a dom0's, not the install disk, and a world to back
 * up.  0, or -1 said.
 */
static int
answer_backup(const char *path, const struct install_answer *ans, int dom0)
{
	size_t	w;

	if (!dom0) {
		warnx("%s: backup_disk: dom0 only", path);
		return (-1);
	}
	if (strcmp(ans->backup_disk, ans->disk) == 0) {
		warnx("%s: backup_disk: install disk", path);
		return (-1);
	}
	for (w = 0; w < ans->nworld && !answer_world_backup(ans,
	    &ans->world[w]); w++)
		;
	if (w == ans->nworld) {
		warnx("%s: backup_disk: no A/B container world", path);
		return (-1);
	}
	return (0);
}

/* Each shape, its keys not given its own defaults. */
static void
answer_shapes(struct install_answer *ans)
{
	struct install_shape	*s;
	size_t			 i;

	for (i = 0; i < INSTALL_SHAPES; i++) {
		s = named_get(ans->shape, sizeof(ans->shape[0]), &ans->nshape,
		    INSTALL_SHAPES, shape_defs[i].name);
		answer_default(&s->packages, shape_defs[i].packages);
		answer_default(&s->apps, shape_defs[i].apps);
		answer_default(&s->program, shape_defs[i].program);
	}
}

const struct install_shape *
answer_shape(const struct install_answer *ans, const char *name)
{
	size_t	i;

	for (i = 0; i < ans->nshape; i++)
		if (strcmp(ans->shape[i].name, name) == 0)
			return (&ans->shape[i]);
	return (NULL);
}

/* Does disposables, a session's (NULL: none given), list shape? */
static int
lists(const char *disposables, const char *shape)
{
	return (disposables != NULL && answer_has_set(disposables, shape));
}

int
answer_shape_listed(const struct install_answer *ans, const char *shape)
{
	size_t	i;

	for (i = 0; i < ans->nworld; i++)
		if (answer_world_shape(ans, &ans->world[i], shape))
			return (1);
	for (i = 0; i < ans->nsession; i++)
		if (lists(ans->session[i].disposables, shape))
			return (1);
	return (0);
}

int
answer_world_shape(const struct install_answer *ans,
    const struct install_world *w, const char *shape)
{
	size_t	i;

	if (lists(w->disposables, shape))
		return (1);
	for (i = 0; i < ans->nvm; i++)
		if (strcmp(ans->vm[i].world, w->name) == 0 &&
		    lists(ans->vm[i].disposables, shape))
			return (1);
	return (0);
}

int
answer_parse(const char *path, struct install_answer *ans)
{
	FILE	*fp;
	size_t	 i;
	int	 dom0;

	memset(ans, 0, sizeof(*ans));

	if ((fp = fopen(path, "r")) == NULL) {
		warn("open %s", path);
		return (-1);
	}
	/* conf_lex closes fp either way. */
	if (conf_lex(fp, path, answer_known, answer_apply, ans) != 0) {
		answer_free(ans);
		return (-1);
	}

	/* Every required key must have been set. */
	for (i = 0; i < NFIELDS; i++) {
		if (fields[i].required &&
		    *field_slot(ans, &fields[i]) == NULL) {
			warnx("%s: missing required key: %s", path,
			    fields[i].name);
			answer_free(ans);
			return (-1);
		}
	}

	/* base defaults to the desert (dom0). */
	answer_default(&ans->base, "dom0");
	dom0 = strcmp(ans->base, "dom0") == 0;

	/*
	 * Worlds are the dom0's, at least one; byol is one OS, its sessions
	 * session[] keys.  Package sets: per world on dom0, one list on byol.
	 */
	if (!dom0 && ans->nworld > 0) {
		warnx("%s: byol takes no worlds: world %s", path,
		    ans->world[0].name);
		answer_free(ans);
		return (-1);
	}
	if (!dom0 && ans->nvm > 0) {
		warnx("%s: byol takes no world sessions: session %s; byol's "
		    "is session[%s]", path, ans->vm[0].name, ans->vm[0].name);
		answer_free(ans);
		return (-1);
	}
	if (dom0 && ans->nsession > 0) {
		warnx("%s: dom0 takes no byol sessions: session %s; "
		    "world's is world_session[%s]", path, ans->session[0].name,
		    ans->session[0].name);
		answer_free(ans);
		return (-1);
	}
	/*
	 * byol is a normal OS with a login account: its user, when the plan
	 * names none, is asked at install, beside its password.  dom0 has
	 * none -- the boot username is the world selector, not a unix user
	 * -- so user/password_hash are meaningless there and stay unset.
	 */
	if (dom0 && ans->nworld == 0) {
		warnx("%s: dom0 is worlds, one at least; this file "
		    "has no world key", path);
		answer_free(ans);
		return (-1);
	}
	if (dom0 && ans->packages != NULL) {
		warnx("%s: packages is byol's; dom0 world names own, "
		    "world_packages", path);
		answer_free(ans);
		return (-1);
	}
	/*
	 * A dom0 is the appliance: always encrypted, no login, its sessions
	 * are its worlds.  byol's keys have no meaning there, and taking one
	 * silently would misstate the install.
	 */
	if (dom0 && (ans->user != NULL || ans->password_hash != NULL ||
	    ans->peers != NULL)) {
		warnx("%s: dom0 takes no user, password_hash or peers: worlds "
		    "are logins, and sessions stay apart", path);
		answer_free(ans);
		return (-1);
	}
	/* WiFi: byol's, the network and its key together. */
	if ((ans->wifi_ssid != NULL) != (ans->wifi_psk != NULL) ||
	    (dom0 && ans->wifi_ssid != NULL)) {
		warnx("%s: wifi_ssid and wifi_psk go together, on byol", path);
		answer_free(ans);
		return (-1);
	}
	if (answer_network(path, ans) != 0 ||
	    (dom0 && answer_worlds(path, ans) != 0) ||
	    (!dom0 && answer_byol_sessions(path, ans,
	    strcmp(ans->network, "dhcp") == 0) != 0)) {
		answer_free(ans);
		return (-1);
	}
	if (!dom0)
		answer_default(&ans->packages, "shell");
	answer_shapes(ans);
	/*
	 * The devices approved at install: a dom0's, whose monitor gives
	 * them; byol's own OS drives its cards.
	 */
	if (!dom0 && (ans->nnic_allow > 0 || ans->nrom_approve > 0)) {
		warnx("%s: %s is dom0's", path, ans->nnic_allow > 0 ?
		    "nic_allow" : "rom_approve");
		answer_free(ans);
		return (-1);
	}
	/* Hotplug is a dom0's policy; byol's is its own OS's. */
	if (ans->allow_hotplug != NULL && !dom0) {
		warnx("%s: allow_hotplug is dom0's", path);
		answer_free(ans);
		return (-1);
	}
	if (ans->dev_vm != NULL && !dom0) {
		warnx("%s: dev_vm is dom0's", path);
		answer_free(ans);
		return (-1);
	}
	answer_default(&ans->allow_hotplug, "no");
	answer_default(&ans->dev_vm, "no");
	answer_default(&ans->erase, "no");
	answer_default(&ans->unattended, "no");
	/* A home's points: the monitor's, a dom0's (byol's home is a dir). */
	if (ans->points != NULL && !dom0) {
		warnx("%s: points are for dom0 with worlds", path);
		answer_free(ans);
		return (-1);
	}
	if (dom0)
		answer_default(&ans->points, "yes");
	/*
	 * The backup disk: a dom0's (byol has no backup place), another
	 * disk than the install's, for an A/B world with a home.
	 */
	if (ans->backup_disk != NULL && answer_backup(path, ans, dom0) != 0) {
		answer_free(ans);
		return (-1);
	}
	/*
	 * Swap, a dom0's or a byol's: partition 2 of its disk, or none;
	 * filled with random data or left as the disk had it.
	 */
	answer_default(&ans->swap, "auto");
	answer_default(&ans->swap_fill, "yes");
	/* Dark is byol's desktop's, its user's choice; a dom0's is its own. */
	if (ans->dark != NULL && dom0) {
		warnx("%s: dark is byol's", path);
		answer_free(ans);
		return (-1);
	}
	if (!dom0)
		answer_default(&ans->dark, "yes");
	/* A restore is byol's, its copy named. */
	if ((ans->restore != NULL || ans->restore_hour != NULL) && (dom0 ||
	    ans->restore == NULL || ans->restore_hour == NULL)) {
		warnx("%s: restore and restore_hour: byol's, both", path);
		answer_free(ans);
		return (-1);
	}
	/* The TPM opens byol's disk; a dom0's boot is its own (later). */
	if (ans->tpm != NULL && dom0) {
		warnx("%s: tpm is byol's", path);
		answer_free(ans);
		return (-1);
	}
	if (!dom0)
		answer_default(&ans->tpm, "no");
	/*
	 * The serial console is byol's: its getty and its stub's command
	 * line.  A dom0 has no login, and its command line is built into
	 * its kernel (kernel/host.fragment CONFIG_CMDLINE_OVERRIDE).
	 */
	if (ans->serial_console != NULL && dom0) {
		warnx("%s: serial_console is byol's", path);
		answer_free(ans);
		return (-1);
	}

	/* hostname is advanced; default it when unset. */
	answer_default(&ans->hostname, "scrotwmos");

	/* repo defaults to the glibc mirror: byol and the worlds are glibc. */
	answer_default(&ans->repo, INSTALL_REPO_DEFAULT);

	return (0);
}

void
answer_free(struct install_answer *ans)
{
	size_t	i, j;

	free(ans->base);
	free(ans->keyboard);
	free(ans->disk);
	free(ans->hostname);
	free(ans->user);
	/* The password hash is a secret (offline-crackable): wipe, don't just
	 * free.  It is also fed to chpasswd on stdin, never left in argv. */
	if (ans->password_hash != NULL)
		explicit_bzero(ans->password_hash, strlen(ans->password_hash));
	free(ans->password_hash);
	free(ans->timezone);
	free(ans->repo);
	free(ans->serial_console);
	free(ans->peers);
	free(ans->wifi_ssid);
	if (ans->wifi_psk != NULL)
		explicit_bzero(ans->wifi_psk, strlen(ans->wifi_psk));
	free(ans->wifi_psk);
	free(ans->network);
	free(ans->address);
	free(ans->gateway);
	free(ans->dns);
	free(ans->allow_hotplug);
	free(ans->dev_vm);
	free(ans->erase);
	free(ans->unattended);
	free(ans->points);
	free(ans->backup_disk);
	free(ans->swap);
	free(ans->swap_fill);
	free(ans->dark);
	free(ans->tpm);
	free(ans->restore);
	free(ans->restore_hour);
	free(ans->packages);
	for (i = 0; i < ans->nworld; i++) {
		free(ans->world[i].name);
		for (j = 0; j < NWORLD_FIELDS; j++)
			free(*field_slot(&ans->world[i], &world_fields[j]));
	}
	for (i = 0; i < ans->nvm; i++) {
		free(ans->vm[i].name);
		for (j = 0; j < NSESSION_FIELDS; j++)
			free(*field_slot(&ans->vm[i], &session_fields[j]));
	}
	for (i = 0; i < ans->nsession; i++) {
		free(ans->session[i].name);
		for (j = 0; j < NSESSION_FIELDS; j++)
			free(*field_slot(&ans->session[i], &session_fields[j]));
	}
	for (i = 0; i < ans->nnic_allow; i++) {
		free(ans->nic_allow[i].addr);
		free(ans->nic_allow[i].value);
	}
	for (i = 0; i < ans->nrom_approve; i++) {
		free(ans->rom_approve[i].addr);
		free(ans->rom_approve[i].value);
	}
	for (i = 0; i < ans->nshape; i++) {
		free(ans->shape[i].name);
		for (j = 0; j < NSHAPE_FIELDS; j++)
			free(*field_slot(&ans->shape[i], &shape_fields[j]));
	}
	memset(ans, 0, sizeof(*ans));
}
