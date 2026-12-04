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

#include "kernel/fb_cmdline.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * A parameter, not a substring.  strstr alone would accept
 * "notswm_fb=" and "init=/bin/shswm_fb=" — the token has to begin
 * the line or follow a space to be the token we mean.  Returns the
 * first byte after key, or NULL.
 */
static const char *
cmdline_token(const char *line, const char *key)
{
	const char	*p;

	for (p = line;; p++) {
		p = strstr(p, key);
		if (p == NULL)
			return (NULL);
		if (p == line || p[-1] == ' ')
			return (p + strlen(key));
	}
}

/*
 * A decimal id at *pp: digits only (strtoul would take a sign and
 * leading space), and at or above SESSION_UID_FLOOR — so never zero,
 * never below the floor, never (uid_t)-1.  On success *pp is the
 * first byte after the digits.
 */
static int
cmdline_id(const char **pp, uint32_t *id)
{
	const char	*p = *pp;
	char		*end;
	unsigned long	 v;

	if (*p < '0' || *p > '9')
		return (-1);
	errno = 0;
	v = strtoul(p, &end, 10);
	if (errno != 0 || end == p || v < SESSION_UID_FLOOR ||
	    v >= 0xFFFFFFFFUL)		/* below the floor, or (uid_t)-1 */
		return (-1);
	*id = (uint32_t)v;
	*pp = end;
	return (0);
}

int
user_cmdline_parse(const char *line, char *name, size_t namelen,
    uint32_t *uid, uint32_t *gid)
{
	const char	*p, *colon;
	char		 tmp[SESSION_USER_MAX + 1];
	uint32_t	 u, g;
	size_t		 n;

	if (line == NULL || name == NULL || namelen < sizeof(tmp))
		return (-1);
	p = cmdline_token(line, "swm_user=");
	if (p == NULL)
		return (-1);
	colon = strchr(p, ':');
	if (colon == NULL)
		return (-1);
	n = (size_t)(colon - p);
	if (n == 0 || n > SESSION_USER_MAX)
		return (-1);
	memcpy(tmp, p, n);
	tmp[n] = '\0';
	if (!session_user_ok(tmp))
		return (-1);
	p = colon + 1;
	if (cmdline_id(&p, &u) != 0 || *p != ':')
		return (-1);
	p++;
	if (cmdline_id(&p, &g) != 0)
		return (-1);
	/* One token: anything but a separator after it is a malformed line. */
	if (*p != '\0' && *p != ' ' && *p != '\n')
		return (-1);

	memcpy(name, tmp, n + 1);
	*uid = u;
	*gid = g;
	return (0);
}

int
fb_cmdline_parse(const char *line, uint64_t *base, uint64_t *size)
{
	const char	*p;
	char		*end;
	unsigned long	 kib, addr;

	if (line == NULL)
		return (-1);
	p = cmdline_token(line, "swm_fb=");
	if (p == NULL)
		return (-1);

	/*
	 * Digits only, both here and for the address below.  strtoul
	 * takes a sign and leading space, and it takes them silently:
	 * "-1000" in hex is 0xfffffffffffff000, which is page-aligned
	 * and non-zero, so every check after it passes and the guest
	 * maps at an offset the kernel reads as negative.  cmdline_id
	 * has said this since it was written; this parser is the other
	 * half of the same untrusted line.
	 */
	if (*p < '0' || *p > '9')
		return (-1);
	errno = 0;
	kib = strtoul(p, &end, 10);
	if (errno != 0 || end == p || *end != 'K' || kib == 0)
		return (-1);
	/*
	 * Bound before multiplying, not after.  kib is whatever the
	 * line said, and kib * 1024 wraps silently for values a line
	 * can trivially contain.  A window larger than this is not a
	 * window, it is a mistake or an attack.
	 */
	if (kib > FB_MAX_KIB)
		return (-1);
	if (end[1] != '@' || end[2] != '0' || end[3] != 'x')
		return (-1);

	p = end + 4;
	if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
	    (*p >= 'A' && *p <= 'F')))
		return (-1);
	errno = 0;
	addr = strtoul(p, &end, 16);
	if (errno != 0 || end == p || addr == 0)
		return (-1);
	/* mmap of an unaligned offset fails; say why here instead. */
	if (addr % (unsigned long)getpagesize() != 0)
		return (-1);
	/* The window must be an address range, not a wrap. */
	if (addr > UINT64_MAX - (unsigned long long)kib * 1024)
		return (-1);
	/* One token: anything but a separator after it is a malformed line. */
	if (*end != '\0' && *end != ' ' && *end != '\n')
		return (-1);

	*base = (uint64_t)addr;
	*size = (uint64_t)kib * 1024;
	return (0);
}

/*
 * The share group the machine was told to join: the token
 * "swm_share=<gid>", a decimal group id at or above the floor, whole,
 * at the line start or after a space.  The host serves the share over a
 * setgid directory owned by this group, so the guest adds it to the
 * user and the shared directory is writable.  Returns the gid, or 0
 * when the token is absent or malformed.
 */
uint32_t
share_cmdline_gid(const char *line)
{
	const char	*p;
	uint32_t	 g;

	if (line == NULL)
		return (0);
	p = cmdline_token(line, "swm_share=");
	if (p == NULL || cmdline_id(&p, &g) != 0)
		return (0);
	/* One token: anything but a separator after it is malformed. */
	if (*p != '\0' && *p != ' ' && *p != '\n')
		return (0);
	return (g);
}

/*
 * The GPU for computing: the token "swm_gpu=compute", whole, at the line
 * start or after a space; any other value of the token, or none, is
 * graphics alone.  1 or 0.
 */
int
gpu_cmdline_compute(const char *line)
{
	const char	*p;

	if (line == NULL)
		return (0);
	p = cmdline_token(line, "swm_gpu=");
	if (p == NULL || strncmp(p, "compute", 7) != 0)
		return (0);
	p += 7;
	return (*p == '\0' || *p == ' ' || *p == '\n');
}

/*
 * The share's sessions: the token "swm_share_peers=<name:uid,...>",
 * whole, at the line start or after a space, shorter than len and a list
 * session_peers_ok takes, copied to out.  0, or -1 with out "" when
 * absent or malformed -- then the guest names no peer, and the share
 * works as before, by number.
 */
int
share_cmdline_peers(const char *line, char *out, size_t len)
{
	const char	*p;
	size_t		 n;

	if (len == 0)
		return (-1);
	out[0] = '\0';
	if (line == NULL || (p = cmdline_token(line,
	    "swm_share_peers=")) == NULL)
		return (-1);
	n = strcspn(p, " \n");
	if (n == 0 || n >= len)
		return (-1);
	memcpy(out, p, n);
	out[n] = '\0';
	if (!session_peers_ok(out)) {
		out[0] = '\0';
		return (-1);
	}
	return (0);
}

/*
 * Whether the machine was told it has a share.  The guest mounts the
 * virtio-fs tag only when this says so, so a share that should mount and
 * does not is a loud failure, not silence.
 */
int
share_cmdline_present(const char *line)
{
	return (share_cmdline_gid(line) != 0);
}

/*
 * The token key + word in line, whole and once: 1; absent: 0; another
 * word, or the key twice: -1.
 */
static int
role_word(const char *line, const char *key, const char *word)
{
	const size_t	 n = strlen(word);
	const char	*p;

	if (line == NULL || (p = cmdline_token(line, key)) == NULL)
		return (0);
	if (strncmp(p, word, n) != 0 ||
	    (p[n] != '\0' && p[n] != ' ' && p[n] != '\n') ||
	    cmdline_token(p, key) != NULL)
		return (-1);
	return (1);
}

/*
 * The machine's net role: the token "swm_net=<role>", which only the
 * trunk's VMM writes (-T).  The set of roles is closed: "trunk", whole,
 * then a separator.  Absent is NET_ROLE_NONE, a client or a machine with
 * no net.  Present and anything else -- an unknown role, a role with a
 * tail, a second swm_net token -- is -1: the guest powers off rather
 * than guess which machine it is.
 */
int
net_role_cmdline(const char *line)
{
	switch (role_word(line, NET_ROLE_KEY, NET_ROLE_TRUNK_WORD)) {
	case 0:
		return (NET_ROLE_NONE);
	case 1:
		return (NET_ROLE_TRUNK);
	default:
		return (-1);
	}
}

int
net_devvm_cmdline(const char *line)
{
	return (role_word(line, NET_DEVVM_KEY, NET_DEVVM_WORD));
}

/*
 * A role's token key + word in line, whole and once, and none of the
 * words in other, which only other machines are given, beside it: 1.
 * Absent: 0.  Anything else: -1.
 */
static int
role_alone(const char *line, const char *key, const char *word,
    const char *const *other, size_t nother)
{
	size_t	i;
	int	r;

	if ((r = role_word(line, key, word)) <= 0)
		return (r);
	for (i = 0; i < nother; i++)
		if (cmdline_token(line, other[i]) != NULL)
			return (-1);
	return (1);
}

/*
 * The gfx VM's role: the token "swm_gfx=trunk", whole, once, which only
 * its VMM writes (-W), and none of the words it never writes beside it.
 * Absent is GFX_ROLE_NONE, every other machine; anything else is -1.
 */
int
gfx_role_cmdline(const char *line)
{
	static const char *const	 other[] = {
		NET_ROLE_KEY, NET_DNS_KEY, NET_NTP_KEY, NET_DEVVM_KEY,
		DEV_ROLE_KEY, DISK_ROLE_KEY, "swm_share=", "swm_user=",
		"swm_fb="
	};

	switch (role_alone(line, GFX_ROLE_KEY, GFX_ROLE_TRUNK_WORD, other,
	    sizeof(other) / sizeof(other[0]))) {
	case 0:
		return (GFX_ROLE_NONE);
	case 1:
		return (GFX_ROLE_TRUNK);
	default:
		return (-1);
	}
}

/*
 * The device VM's role: the token "swm_dev=usb", whole, once, which only
 * its VMM writes (-O), and none of the words it never writes beside it.
 * Absent is DEV_ROLE_NONE, every other machine; anything else is -1.
 */
int
dev_role_cmdline(const char *line)
{
	static const char *const	 other[] = {
		NET_ROLE_KEY, NET_DNS_KEY, NET_NTP_KEY, NET_DEVVM_KEY,
		GFX_ROLE_KEY, DISK_ROLE_KEY, "swm_share=", "swm_user=",
		"swm_fb="
	};

	switch (role_alone(line, DEV_ROLE_KEY, DEV_ROLE_USB_WORD, other,
	    sizeof(other) / sizeof(other[0]))) {
	case 0:
		return (DEV_ROLE_NONE);
	case 1:
		return (DEV_ROLE_USB);
	default:
		return (-1);
	}
}

/*
 * The disk VM's role: the token "swm_disk=fuse", whole, once, which only
 * its VMM writes (-x), and none of the words it never writes beside it;
 * its user's swm_user is.  Absent is DISK_ROLE_NONE; anything else -1.
 */
int
disk_role_cmdline(const char *line)
{
	static const char *const	 other[] = {
		NET_ROLE_KEY, NET_DNS_KEY, NET_NTP_KEY, NET_DEVVM_KEY,
		GFX_ROLE_KEY, DEV_ROLE_KEY, "swm_share=", "swm_fb="
	};

	switch (role_alone(line, DISK_ROLE_KEY, DISK_ROLE_FUSE_WORD, other,
	    sizeof(other) / sizeof(other[0]))) {
	case 0:
		return (DISK_ROLE_NONE);
	case 1:
		return (DISK_ROLE_FUSE);
	default:
		return (-1);
	}
}

/*
 * Whether a dropped process's supplementary group set is exactly what
 * the guest is allowed to keep.  `field` is the text after "Groups:" in
 * /proc/<pid>/status -- a space/tab separated list, the trailing space
 * the kernel emits included.  With a share, the one allowed group is
 * share_gid and no other; without a share (share_gid 0), none at all.
 * Returns 1 when the set is exactly that, 0 otherwise -- a botched drop
 * the guest's PID 1 turns into a SIGKILL.  Its own function so the one
 * branch a live VM had to catch by hand is unit-testable.
 */
int
groups_field_ok(const char *field, uint32_t share_gid)
{
	const char	*g;
	char		*end;
	unsigned long	 v;

	if (field == NULL)
		return (0);
	g = field + strspn(field, " \t");
	if (share_gid == 0)
		return (*g == '\0');
	v = strtoul(g, &end, 10);
	return (end != g && v == share_gid && end[strspn(end, " \t")] == '\0');
}

/*
 * A dotted quad at *pp: four decimal parts, each 0-255, one to three
 * digits, no sign, no space.  0 and the address, host order, with *pp
 * past it; -1 otherwise.
 */
static int
cmdline_quad(const char **pp, uint32_t *a)
{
	const char	*p = *pp;
	uint32_t	 v = 0, part;
	int		 i, n;

	for (i = 0; i < 4; i++) {
		if (i > 0 && *p++ != '.')
			return (-1);
		for (n = 0, part = 0; n < 3 && p[n] >= '0' && p[n] <= '9'; n++)
			part = part * 10 + (uint32_t)(p[n] - '0');
		if (n == 0 || part > 255 || (p[n] >= '0' && p[n] <= '9'))
			return (-1);
		p += n;
		v = v << 8 | part;
	}
	*a = v;
	*pp = p;
	return (0);
}

/* Whether p is the end of a token: the line's end, a space or a newline. */
static int
cmdline_end(const char *p)
{
	return (*p == '\0' || *p == ' ' || *p == '\n');
}

int
net_dns_cmdline(const char *line, uint32_t *a)
{
	const char	*p;

	if (line == NULL || (p = cmdline_token(line, NET_DNS_KEY)) == NULL)
		return (0);
	if (cmdline_quad(&p, a) != 0 || !cmdline_end(p) ||
	    cmdline_token(p, NET_DNS_KEY) != NULL)
		return (-1);
	return (1);
}

int
net_ntp_quads(const char **pp, uint32_t *a)
{
	const char	*p = *pp;
	int		 i, n = 0;

	do {
		if (n == NET_NTP_MAX || cmdline_quad(&p, &a[n]) != 0 ||
		    a[n] == 0)
			return (-1);
		for (i = 0; i < n; i++)
			if (a[i] == a[n])
				return (-1);
		n++;
	} while (*p++ == ',');
	*pp = p - 1;
	return (n);
}

int
net_ntp_cmdline(const char *line, uint32_t *a)
{
	const char	*p;
	int		 n;

	if (line == NULL || (p = cmdline_token(line, NET_NTP_KEY)) == NULL)
		return (0);
	if ((n = net_ntp_quads(&p, a)) == -1 || !cmdline_end(p) ||
	    cmdline_token(p, NET_NTP_KEY) != NULL)
		return (-1);
	return (n);
}

uint32_t
ip_dns0_cmdline(const char *line)
{
	const char	*p;
	uint32_t	 a;
	int		 colons;

	if (line == NULL || (p = cmdline_token(line, "ip=")) == NULL)
		return (0);
	/* Past seven ':' of client:server:gw:mask:host:dev:autoconf: dns0. */
	for (colons = 0; colons < 7; p++) {
		if (cmdline_end(p))
			return (0);
		if (*p == ':')
			colons++;
	}
	if (cmdline_quad(&p, &a) != 0 || (!cmdline_end(p) && *p != ':'))
		return (0);
	return (a);
}
