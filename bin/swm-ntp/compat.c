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
 * compat.c -- OpenBSD's ntpd, vendored unchanged (VENDOR), on Linux in
 * the net VM.  Three kinds of thing:
 *
 *  - OpenBSD libc calls Linux lacks: getexecpath, setproctitle,
 *    freezero, adjfreq, the securelevel sysctl, unveil.  pledge is
 *    pledge.c's.
 *  - What swm-ntp does not run, stubbed: the control socket, the
 *    listeners (no server), the sensors, the constraints (no TLS), and
 *    MD5 (an IPv6 server's reference id: IPv6 servers are refused).
 *  - parse_config: parse.y's server rule for a list of IPv4 addresses,
 *    the -f argument; no file, no yacc.  And, by --wrap, the two NSS
 *    lookups the engine makes, answered with no /etc in the image.
 */

#include <sys/sysctl.h>
#include <sys/timex.h>

#include <arpa/inet.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <pwd.h>
#include <stdarg.h>
#include <unistd.h>

#include "ntpd.h"
#include "md5.h"
#include "swm_ntp.h"

int
getexecpath(char *buf, size_t len)
{
	ssize_t	n;

	if ((n = readlink("/proc/self/exe", buf, len)) == -1)
		return (-1);
	if ((size_t)n >= len) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	buf[n] = '\0';
	return (0);
}

void
setproctitle(const char *fmt, ...)
{
	(void)fmt;
}

void
freezero(void *p, size_t n)
{
	if (p == NULL)
		return;
	explicit_bzero(p, n);
	free(p);
}

/*
 * adjfreq(2): the frequency in ns/s shifted left 32, set from *freq and
 * read into *oldfreq.  adjtimex's is ppm shifted left 16: ns/s is ppm x
 * 1000, so the one is the other x 2^16 / 1000.  The kernel clamps the
 * set value to 500 ppm, and says so by none.
 */
int
adjfreq(const int64_t *freq, int64_t *oldfreq)
{
	struct timex	tx;

	memset(&tx, 0, sizeof(tx));
	if (freq != NULL) {
		tx.modes = ADJ_FREQUENCY;
		tx.freq = (long)(*freq / 1000 / (1LL << 16));
	}
	if (adjtimex(&tx) == -1)
		return (-1);
	if (oldfreq != NULL)
		*oldfreq = (int64_t)tx.freq * 1000 * (1LL << 16);
	return (0);
}

/* The one sysctl ntpd reads: the securelevel, which Linux has not. */
int
sysctl(const int *mib, u_int n, void *old, size_t *oldlen, void *new,
    size_t newlen)
{
	if (n != 2 || mib[0] != CTL_KERN || mib[1] != KERN_SECURELVL ||
	    new != NULL || newlen != 0 || *oldlen < sizeof(int)) {
		errno = EINVAL;
		return (-1);
	}
	*(int *)old = 0;
	*oldlen = sizeof(int);
	return (0);
}

/* The parent's only unveil is its own program, for the constraints. */
int
unveil(const char *path, const char *perm)
{
	(void)path;
	(void)perm;
	return (0);
}

void
MD5Init(MD5_CTX *c)
{
	(void)c;
	abort();
}

void
MD5Update(MD5_CTX *c, const void *p, size_t n)
{
	(void)c;
	(void)p;
	(void)n;
	abort();
}

void
MD5Final(uint8_t *d, MD5_CTX *c)
{
	(void)d;
	(void)c;
	abort();
}

/* --- not run: control, listeners, sensors, constraints ---------------- */

/*
 * The engine polls the control socket's fd: a pipe's read end whose
 * write end stays open is one that never wakes it.
 */
int
control_init(char *path)
{
	int	p[2];

	(void)path;
	if (pipe2(p, O_CLOEXEC) == -1)
		return (-1);
	return (p[0]);
}

int
control_check(char *path)
{
	(void)path;
	return (0);
}

int
control_listen(int fd)
{
	(void)fd;
	return (0);
}

int
control_accept(int fd)
{
	(void)fd;
	return (0);
}

int
control_dispatch_msg(struct pollfd *pfd, u_int *cnt)
{
	(void)pfd;
	(void)cnt;
	return (0);
}

int
setup_listeners(struct servent *se, struct ntpd_conf *c, u_int *cnt)
{
	(void)se;
	(void)c;
	*cnt = 0;
	return (0);
}

int
server_dispatch(int fd, struct ntpd_conf *c)
{
	(void)fd;
	(void)c;
	return (0);
}

void
sensor_init(void)
{
}

int
sensor_scan(void)
{
	return (0);
}

void
sensor_query(struct ntp_sensor *s)
{
	(void)s;
}

u_int	constraint_cnt;

void
constraint_purge(void)
{
}

void
constraint_reset(void)
{
}

int
constraint_init(struct constraint *c)
{
	(void)c;
	return (0);
}

int
constraint_query(struct constraint *c, int synced)
{
	(void)c;
	(void)synced;
	return (0);
}

int
constraint_check(double t)
{
	(void)t;
	return (0);
}

void
constraint_msg_dns(u_int32_t id, u_int8_t *p, size_t n)
{
	(void)id;
	(void)p;
	(void)n;
}

void
constraint_msg_result(u_int32_t id, u_int8_t *p, size_t n)
{
	(void)id;
	(void)p;
	(void)n;
}

void
constraint_msg_close(u_int32_t id, u_int8_t *p, size_t n)
{
	(void)id;
	(void)p;
	(void)n;
}

void
priv_constraint_msg(u_int32_t id, u_int8_t *p, size_t n, char *path,
    int argc, char **argv)
{
	(void)id;
	(void)p;
	(void)n;
	(void)path;
	(void)argc;
	(void)argv;
}

void
priv_constraint_child(const char *dir, uid_t uid, gid_t gid)
{
	(void)dir;
	(void)uid;
	(void)gid;
	fatalx("no constraints in swm-ntp");
}

void
priv_constraint_kill(u_int32_t id)
{
	(void)id;
}

int
priv_constraint_dispatch(struct pollfd *pfd)
{
	(void)pfd;
	return (0);
}

void
priv_constraint_check_child(pid_t pid, int status)
{
	(void)pid;
	(void)status;
}

/* --- the config: -f's list of addresses --------------------------------- */

/*
 * parse.y's "server <address>" for each IPv4 address in the comma list
 * filename -- the -f argument, which each child's argv carries too --
 * and settime: the one step at start, OpenNTPD's -s (the gate is
 * swm_ntp.c's), but for a start PID 1 marks SWM_NTP_NOSTEP in the
 * environment -- every one after a boot's first: a restart does not
 * step the net VM again.  An address that is not IPv4, an empty one, or more
 * than SWM_NTP_SERVERS: -1, said.
 */
int
parse_config(const char *filename, struct ntpd_conf *xconf)
{
	struct ntp_peer		*p;
	struct ntp_addr		*h;
	struct sockaddr_in	*sin;
	struct in_addr		 in;
	char			 buf[SWM_NTP_SERVERS * (INET_ADDRSTRLEN + 1)];
	char			*s, *next;
	int			 n = 0;

	conf = xconf;
	TAILQ_INIT(&conf->listen_addrs);
	TAILQ_INIT(&conf->ntp_peers);
	TAILQ_INIT(&conf->ntp_conf_sensors);
	TAILQ_INIT(&conf->constraints);
	if (strlcpy(buf, filename, sizeof(buf)) >= sizeof(buf)) {
		log_warnx("servers: %s: too long", filename);
		return (-1);
	}
	for (s = buf; s != NULL; s = next) {
		if ((next = strchr(s, ',')) != NULL)
			*next++ = '\0';
		if (inet_pton(AF_INET, s, &in) != 1 || ++n > SWM_NTP_SERVERS) {
			log_warnx("servers: %s: not up to %d IPv4 addresses",
			    filename, SWM_NTP_SERVERS);
			return (-1);
		}
		if ((h = calloc(1, sizeof(*h))) == NULL)
			fatal(NULL);
		sin = (struct sockaddr_in *)&h->ss;
		sin->sin_family = AF_INET;
		sin->sin_addr = in;
		p = new_peer();
		p->addr = h;
		p->weight = 1;
		p->addr_head.a = h;
		p->addr_head.pool = 0;
		if ((p->addr_head.name = strdup(s)) == NULL)
			fatal(NULL);
		p->state = STATE_DNS_DONE;
		TAILQ_INSERT_TAIL(&conf->ntp_peers, p, entry);
	}
	conf->settime = getenv(SWM_NTP_NOSTEP) == NULL;
	return (0);
}

/* --- NSS, by --wrap: no /etc in the net VM ------------------------------ */

struct passwd	*__wrap_getpwnam(const char *);
struct servent	*__wrap_getservbyname(const char *, const char *);
void		__wrap_endservent(void);

/* NTPD_USER: the uid PID 1 names it, an empty root-owned directory. */
struct passwd *
__wrap_getpwnam(const char *name)
{
	static struct passwd	pw;

	if (strcmp(name, NTPD_USER) != 0) {
		errno = ENOENT;
		return (NULL);
	}
	memset(&pw, 0, sizeof(pw));
	pw.pw_name = (char *)NTPD_USER;
	pw.pw_passwd = (char *)"*";
	pw.pw_uid = SWM_NTP_UID;
	pw.pw_gid = SWM_NTP_UID;
	pw.pw_dir = (char *)SWM_NTP_EMPTY;
	pw.pw_shell = (char *)"/nonexistent";
	return (&pw);
}

/* "ntp"/"udp": 123, the one service the engine looks up. */
struct servent *
__wrap_getservbyname(const char *name, const char *proto)
{
	static struct servent	se;
	static char		*aliases[1];

	if (strcmp(name, "ntp") != 0 || strcmp(proto, "udp") != 0)
		return (NULL);
	memset(&se, 0, sizeof(se));
	se.s_name = (char *)"ntp";
	se.s_aliases = aliases;
	se.s_port = htons(123);
	se.s_proto = (char *)"udp";
	return (&se);
}

/* The lookup above opened nothing to close. */
void
__wrap_endservent(void)
{
}
