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
 * swmtool vm port and ct port: a guest's port forwards, a VM's and a
 * container's alike, its YAML's forward key (vm_nic.c's words), edited;
 * vmnat told, which lays every guest's (vm_fwds) in its NAT rules
 * (net_nat_bridge_fwd).
 */

#include "installer/vm.h"
#include "installer/sv.h"
#include "lib/libsession/net_nat.h"

#include <netinet/in.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * The host's own socket on proto's port p: a TCP one listening, a UDP one
 * bound, IPv4 or IPv6 (/proc/net's tables, the port the local address's
 * hex after its ':').  1, 0, or -1 said.
 */
int
vm_fwd_listened(uint8_t proto, uint16_t p)
{
	static const char *const	tcp[] = { "/proc/net/tcp",
	    "/proc/net/tcp6", NULL };
	static const char *const	udp[] = { "/proc/net/udp",
	    "/proc/net/udp6", NULL };
	const char *const	*path = proto == IPPROTO_TCP ? tcp : udp;
	FILE			*fp;
	char			 line[512], local[80], st[8];
	unsigned int		 port;
	char			*c;
	int			 i, hit = 0;

	for (i = 0; path[i] != NULL && !hit; i++) {
		if ((fp = fopen(path[i], "re")) == NULL) {
			if (errno == ENOENT)	/* no IPv6 */
				continue;
			warn("%s", path[i]);
			return (-1);
		}
		while (!hit && fgets(line, sizeof(line), fp) != NULL) {
			if (sscanf(line, "%*s %79s %*s %7s", local, st) != 2 ||
			    (c = strrchr(local, ':')) == NULL ||
			    sscanf(c + 1, "%x", &port) != 1)
				continue;
			/* 0A: TCP's LISTEN; a UDP socket bound is one. */
			hit = port == p && (proto == IPPROTO_UDP ||
			    strcmp(st, "0A") == 0);
		}
		(void)fclose(fp);
	}
	return (hit);
}

/*
 * name's forward s: a new one checked against every guest's and the
 * host's own sockets.  0, or -1 said.
 */
static int
fwd_free(const struct net_nat_fwd *x, const char *s)
{
	struct net_nat_fwd	f[VM_FWD_MAX];
	struct vm_text		t;
	size_t			i, n;
	int			l;

	if (vm_text_load(&t) != 0)
		return (-1);
	n = vm_fwds(&t, f, VM_FWD_MAX);
	vm_text_free(&t);
	for (i = 0; i < n; i++)
		if (vm_fwd_same(&f[i], x)) {
			warnx("%s: its host port forwarded already", s);
			return (-1);
		}
	if (n == VM_FWD_MAX) {
		warnx("%s: the box has %d forwards already", s, VM_FWD_MAX);
		return (-1);
	}
	if ((l = vm_fwd_listened(x->proto, x->host)) != 0) {
		if (l == 1)
			warnx("%s: the host listens on its port", s);
		return (-1);
	}
	return (0);
}

int
vm_nat_hup(void)
{
	if (access(VMNAT_SERVICE "/supervise/control", F_OK) != 0)
		return (-1);
	(void)sv_ctl(VMNAT_SERVICE, 'h');
	return (0);
}

void
vm_fwd_tell(void)
{
	/* None held: one line, not sv_ctl's too. */
	if (vm_nat_hup() != 0)
		warnx("vmnat not running: its start lays the forwards and "
		    "pins");
}

int
vm_nat_had(const struct sv_kind *k, const char *name)
{
	struct vm_map	m = { NULL, 0 };
	char		file[PATH_MAX], why[512], *buf;
	size_t		len;
	int		had = 0;

	if (sv_yaml_read(k, name, &buf, &len, file, sizeof(file)) != 0)
		return (0);
	if (vm_map_merge(&m, file, buf, len, why, sizeof(why)) == 0)
		had = vm_map_get(&m, VM_FWD_KEY) != NULL ||
		    vm_map_get(&m, VMNAT_BR) != NULL;
	vm_map_free(&m);
	free(buf);
	return (had);
}

/*
 * The forward s added to or taken from m (add), m name's; with check, an
 * add's address and host port checked here (a user's: vmnat's).  0, -1
 * said.
 */
static int
fwd_edit(struct vm_map *m, const char *name, const char *s, int add,
    int check)
{
	struct net_nat_fwd	 x;
	struct vm_opt		*o;
	uint32_t		 a;
	size_t			 j;

	o = vm_map_get(m, VM_FWD_KEY);
	for (j = 0; o != NULL && j < o->n; j++)
		if (o->v[j] != NULL && strcmp(o->v[j], s) == 0)
			break;
	if (!add) {
		if (o == NULL || j == o->n) {
			warnx("%s: no forward %s", name, s);
			return (-1);
		}
		free(o->v[j]);
		memmove(&o->v[j], &o->v[j + 1], (o->n - j - 1) *
		    sizeof(*o->v));
		if (--o->n == 0)
			vm_map_del(m, VM_FWD_KEY);
		return (0);
	}
	if (o != NULL && j < o->n) {
		warnx("%s: has %s already", name, s);
		return (-1);
	}
	if (check && vm_nat_addr_get(m, &a) != 1) {
		warnx("%s: no %s address: a forward needs one", name,
		    VMNAT_BR);
		return (-1);
	}
	if (vm_fwd_parse(s, &x) != 0 || (check && fwd_free(&x, s) != 0))
		return (-1);
	if (vm_map_add(m, VM_FWD_KEY, s) != 0) {
		warn("%s", name);
		return (-1);
	}
	vm_map_get(m, VM_FWD_KEY)->list = 1;
	return (0);
}

int
vm_port(const struct sv_kind *k, const char *name, int add, const char *s,
    int (*ask)(const char *, const struct vm_map *))
{
	struct net_nat_fwd	 x;
	struct vm_map		 m = { NULL, 0 };
	char			 file[PATH_MAX], why[512], head[512], *buf;
	size_t			 len, hn;
	int			 lk, klk = -1, rc = 1;

	if (vm_fwd_parse(s, &x) != 0) {
		if (x.host != 0 && vm_fwd_reserved(x.proto, x.host))
			warnx("%s: the box's own port: no forward takes it",
			    s);
		else
			warnx("%s: not proto:host:guest (tcp or udp, ports 1 "
			    "to 65535)", s);
		return (2);
	}
	/* The VMs' lock first, then the kind's, as create takes them. */
	if (ask != NULL)
		lk = -1;
	else if ((lk = vm_lock()) < 0)
		return (1);
	if (k != &vm_kind && (klk = vm_dir_lock(k->dir, k->kind)) < 0) {
		(void)close(lk);
		return (1);
	}
	if (sv_yaml_read(k, name, &buf, &len, file, sizeof(file)) != 0)
		goto out;
	/* The YAML's first line, create's word for it, kept. */
	head[0] = '\0';
	if (len > 0 && buf[0] == '#' && (hn = strcspn(buf, "\n")) + 2 <
	    sizeof(head) && hn < len) {
		memcpy(head, buf, hn + 1);
		head[hn + 1] = '\0';
	}
	if (vm_map_merge(&m, file, buf, len, why, sizeof(why)) != 0)
		warnx("%s", why);
	else if (fwd_edit(&m, name, s, add, ask == NULL) == 0 &&
	    (ask == NULL || ask(name, &m) == 0) &&
	    vm_yaml_write(file, &m, head[0] != '\0' ? head : NULL) == 0) {
		printf("%s: forward %s %s\n", name, s, add ? "added" :
		    "removed");
		(void)fflush(stdout);
		if (ask == NULL)
			vm_fwd_tell();
		rc = 0;
	}
	free(buf);
	vm_map_free(&m);
out:
	if (klk >= 0)
		(void)close(klk);
	if (lk >= 0)
		(void)close(lk);
	return (rc);
}
