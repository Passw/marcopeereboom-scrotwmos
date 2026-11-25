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
 * A VM's config: qemu's command line as YAML.  One map; each key is an
 * option, -key; a value is one word after it, an opaque string as
 * written (no YAML typing: no, 22:22 and 0x10 stay words); a list
 * repeats the option, one item each; an empty value is a bare flag.
 *
 *	m: 2G
 *	snapshot:
 *	drive:
 *	  - file=a.img,if=virtio
 *	  - file=b.img,if=virtio
 *
 * is -m 2G -snapshot -drive file=a.img,if=virtio -drive
 * file=b.img,if=virtio.  libyaml's events read it; only maps, lists and
 * plain or quoted scalars are taken, and anything else (anchors,
 * aliases, tags, directives, block scalars, a second document, a map
 * or a list under a key's list, a key twice) is refused at its line.
 * The options the tool sets itself, and the ids it gives, are refused;
 * its own keys (update; console, serial or virtio: the tool's console a
 * serial port or a virtconsole) are no options of qemu's; nic, its
 * NICs, gives qemu the words the tool makes of it.  create's keys
 * (disk, vars) are a size's and a fragment's, refused in a VM's own.
 * vm_map_merge reads a fragment into a map, each of its keys replacing
 * the map's, and vm_map_yaml writes the map back (vm_image.c's create
 * and clone).
 */

#include "installer/ct.h"
#include "lib/libsession/net_nat.h"

#include <yaml.h>

#include <arpa/inet.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The options the tool sets, and those that would hand qemu to another:
 * a monitor (a chardev's mon: too, argv_take), a debugger's stub (gdb,
 * s), qtest's, a migration's input, a stop before the first
 * instruction, its process away from runit (daemonize, run-with), and
 * the tool's seccomp filter (sandbox).  A guard of the tool's own
 * options: a VM's YAML is root's.
 */
static const char *const	vm_reserved[] = {
	"name", "qmp", "qmp-pretty", "monitor", "mon", "daemonize",
	"readconfig", "gdb", "s", "qtest", "incoming", "S", "run-with",
	"sandbox", NULL
};

/*
 * qemu's seccomp filter, set before any device: no obsolete calls, no
 * setuid or new privileges, no fork or exec, no scheduler or affinity
 * change.  A bridge NIC's tap is vm_taps_make's, its fd qemu's: qemu
 * spawns no helper.
 */
#define VM_SANDBOX	"on,obsolete=deny,elevateprivileges=deny,spawn=deny," \
			    "resourcecontrol=deny"

/*
 * The tool's own keys, none of qemu's: update, the seed's (vm_image.c);
 * console, its console's kind (vm_argv_make); VM_FWD_KEY, its port
 * forwards (vm_fwd.c), vmnat's; VM_IMAGE_KEY, the image it was made
 * from (vm_image.c); VM_VERSION_KEY, its format (option checks it).
 * VM_NIC_KEY, its NICs (vm_nic.c), is the tool's too: argv_take makes
 * qemu's words of it.
 */
static const char *const	vm_tool_keys[] = { "update", "console",
    VM_FWD_KEY, VM_IMAGE_KEY, VM_VERSION_KEY, NULL };

/* A forward's value, a VM's or a container's: NULL, or why not one. */
static const char *
fwd_take(const char *v)
{
	struct net_nat_fwd	f;

	return (v == NULL || vm_fwd_parse(v, &f) != 0 ?
	    "proto:host:guest, tcp or udp, ports 1 to 65535" : NULL);
}

/*
 * create's keys, a size's disk and a fragment's vars and seed: it takes
 * them out of the YAML it writes, so a VM's own refuses them
 * (vm_argv_make).
 */
static const char *const	vm_create_keys[] = { "disk", "vars", "seed",
    NULL };

/* The ids of the tool's own console: swm*, in any option. */
#define VM_ID_RESERVED	"id=swm"

/* A key's longest, and the most keys a map has. */
#define VM_KEY_MAX	32
#define VM_KEYS_MAX	256

void
vm_argv_free(struct vm_argv *a)
{
	size_t	i;

	for (i = 0; i < a->n; i++)
		free(a->v[i]);
	free(a->v);
	a->v = NULL;
	a->n = a->cap = 0;
}

/* s (n bytes) as a's next word.  0, or -1 (no memory, or too many). */
static int
argv_add(struct vm_argv *a, const char *s, size_t n)
{
	char	**v;
	size_t	  cap;

	if (a->n + 1 >= VM_ARGV_MAX)
		return (-1);
	if (a->n + 1 >= a->cap) {
		cap = a->cap == 0 ? 32 : a->cap * 2;
		if ((v = realloc(a->v, cap * sizeof(*v))) == NULL)
			return (-1);
		a->v = v;
		a->cap = cap;
	}
	if ((a->v[a->n] = strndup(s, n)) == NULL)
		return (-1);
	a->v[++a->n] = NULL;
	return (0);
}

/* s, a C string, as a's next word. */
static int
argv_word(struct vm_argv *a, const char *s)
{
	return (argv_add(a, s, strlen(s)));
}

int
vm_name_ok(const char *name)
{
	size_t	i;

	if (name[0] == '\0' || name[0] == '-' || name[0] == '_')
		return (0);
	for (i = 0; name[i] != '\0'; i++)
		if (i >= VM_NAME_MAX || !((name[i] >= 'a' && name[i] <= 'z') ||
		    (name[i] >= 'A' && name[i] <= 'Z') ||
		    (name[i] >= '0' && name[i] <= '9') || name[i] == '-' ||
		    name[i] == '_'))
			return (0);
	return (1);
}

int
vm_image_name_ok(const char *image)
{
	size_t	i;

	if (!((image[0] >= 'a' && image[0] <= 'z') ||
	    (image[0] >= 'A' && image[0] <= 'Z') ||
	    (image[0] >= '0' && image[0] <= '9')))
		return (0);
	for (i = 0; image[i] != '\0'; i++)
		if (i >= VM_IMAGE_MAX || !((image[i] >= 'a' &&
		    image[i] <= 'z') || (image[i] >= 'A' && image[i] <= 'Z') ||
		    (image[i] >= '0' && image[i] <= '9') || image[i] == '.' ||
		    image[i] == '_' || image[i] == '-'))
			return (0);
	return (1);
}

const char *
ct_user_refuse(const struct ct_conf *c)
{
	size_t	i;

	if (c->net == CT_NET_BRIDGE && !c->asked)
		return ("a user's YAML asks for its NICs: no mac, bridge or "
		    "lan0 address of its own, vmnat's");
	for (i = 0; i < c->nbind; i++)
		if (c->bind[i].dev)
			return ("a device bind: a user's mounts are nodev");
	return (NULL);
}

/* A host port of -f's, 1 to 65535: 0, or -1. */
static int
rec_port(const char *v, uint16_t *port)
{
	unsigned long	 n;
	char		*e;

	errno = 0;
	n = strtoul(v, &e, 10);
	if (errno != 0 || e == v || *e != '\0' || n == 0 || n > 65535)
		return (-1);
	*port = (uint16_t)n;
	return (0);
}

int
ct_granted(const struct ct_record *r, uint16_t port)
{
	size_t	i;

	for (i = 0; i < r->nport; i++)
		if (r->port[i] == port)
			return (1);
	return (0);
}

const char *
ct_grant_add(struct ct_record *r, const char *port, const char *lan)
{
	struct ct_lan	 l;
	const char	*why;
	uint16_t	 x;
	size_t		 i;

	if (port != NULL) {
		if (rec_port(port, &x) != 0)
			return ("a port, 1 to 65535");
		if (ct_granted(r, x))
			return ("a port twice");
		if (r->nport == VM_FWD_MAX)
			return ("past " CT_STR(VM_FWD_MAX) " ports");
		r->port[r->nport++] = x;
		return (NULL);
	}
	if ((why = ct_lan_parse(lan, &l)) != NULL)
		return (why);
	for (i = 0; i < r->nlan; i++)
		if ((l.dhcp && r->lan[i].dhcp) ||
		    (!l.dhcp && r->lan[i].addr == l.addr))
			return ("a lan0 twice");
	if (r->nlan == CT_REC_LANS)
		return ("past " CT_REC_LANS_S " lan0s");
	r->lan[r->nlan++] = l;
	return (NULL);
}

int
ct_grants_read(const struct vm_map *m, struct ct_record *r, char *why,
    size_t wn)
{
	const struct vm_opt	*o;
	const char		*w;
	size_t			 i;

	r->nport = r->nlan = 0;
	for (i = 0; (o = vm_map_get(m, "ports")) != NULL && i < o->n; i++)
		if (o->v[i] == NULL ||
		    (w = ct_grant_add(r, o->v[i], NULL)) != NULL) {
			(void)snprintf(why, wn, "ports: %s", o->v[i] != NULL ?
			    w : "empty");
			return (-1);
		}
	for (i = 0; (o = vm_map_get(m, "lan0")) != NULL && i < o->n; i++)
		if (o->v[i] == NULL ||
		    (w = ct_grant_add(r, NULL, o->v[i])) != NULL) {
			(void)snprintf(why, wn, "lan0: %s", o->v[i] != NULL ?
			    w : "empty");
			return (-1);
		}
	return (0);
}

int
ct_user_name_ok(const char *u)
{
	size_t	i, n = strlen(u);

	if (n == 0 || n > VM_USER_MAX || !((u[0] >= 'a' && u[0] <= 'z') ||
	    u[0] == '_'))
		return (0);
	for (i = 1; i < n; i++)
		if (!((u[i] >= 'a' && u[i] <= 'z') || (u[i] >= '0' &&
		    u[i] <= '9') || u[i] == '_' || u[i] == '-'))
			return (0);
	return (1);
}

const char *
ct_nat_req_ok(const struct ct_nat_req *q)
{
	size_t	i;
	int	any = 0, fwd = 0;

	if (q->magic != CT_NAT_MAGIC)
		return ("not a request");
	if (q->op != CT_NAT_NICS && q->op != CT_NAT_PORTS)
		return ("no such request");
	if (memchr(q->name, '\0', sizeof(q->name)) == NULL ||
	    !vm_name_ok(q->name))
		return ("not a container's name");
	/* lan0, then vm_brs' in their order, each once, none after a none. */
	for (i = 0; i < CT_NICS_MAX; i++) {
		if (q->nic[i] == CT_NAT_NONE)
			continue;
		if ((i > 0 && q->nic[i - 1] == CT_NAT_NONE) ||
		    q->nic[i] >= CT_NAT_BR + VM_BRS ||
		    (i > 0 && q->nic[i] <= q->nic[i - 1]))
			return ("its NICs: lan0, then " VM_BR_NAMES ", each "
			    "once");
		any = 1;
		fwd |= q->nic[i] >= CT_NAT_BR &&
		    NET_NAT_BR_OUT(&vm_brs[q->nic[i] - CT_NAT_BR]);
	}
	if (q->op == CT_NAT_NICS && !any)
		return ("no NIC");
	if (q->dhcp > 1 || (q->dhcp && q->nic[0] != CT_NAT_LAN &&
	    q->op == CT_NAT_NICS))
		return ("dhcp: lan0's alone");
	if (q->nfwd > CT_FWD_MAX)
		return ("past " CT_FWD_MAX_S " forwards");
	for (i = 0; i < q->nfwd; i++)
		if ((q->fwd[i].proto != IPPROTO_TCP &&
		    q->fwd[i].proto != IPPROTO_UDP) || q->fwd[i].host == 0 ||
		    q->fwd[i].guest == 0)
			return ("not a forward");
	if (q->nfwd > 0 && q->op == CT_NAT_NICS && !fwd)
		return (VM_FWD_WHY);
	return (NULL);
}

const char *
ct_place_req_ok(const struct ct_place_req *q)
{
	if (q->magic != CT_PLACE_MAGIC)
		return ("not a request");
	if (q->op != CT_PLACE_CREATE && q->op != CT_PLACE_CLONE &&
	    q->op != CT_PLACE_RM)
		return ("no such request");
	if (memchr(q->name, '\0', sizeof(q->name)) == NULL ||
	    !vm_name_ok(q->name))
		return ("not a container's name");
	if (memchr(q->image, '\0', sizeof(q->image)) == NULL)
		return ("not an image's name");
	if (q->op == CT_PLACE_CREATE && !vm_image_name_ok(q->image))
		return ("not an image's name");
	if (q->op == CT_PLACE_CLONE && (!vm_name_ok(q->image) ||
	    strcmp(q->image, q->name) == 0))
		return ("not a container to clone");
	if (q->op == CT_PLACE_RM && q->image[0] != '\0')
		return ("a rm names no image");
	if (q->disk < 0 || q->disk > (1LL << 62))
		return ("not a size");
	if (q->op != CT_PLACE_CREATE && q->disk != 0)
		return ("a disk is a create's");
	if (q->op == CT_PLACE_CREATE && q->disk == 0)
		return ("a create takes a disk limit");
	return (NULL);
}

/* Why, at line (0 based), in err.  -1. */
static int __attribute__((format(printf, 5, 6)))
bad(char *err, size_t errlen, const char *file, size_t line,
    const char *fmt, ...)
{
	va_list	ap;
	int	n;

	n = snprintf(err, errlen, "%s:%zu: ", file, line + 1);
	if (n >= 0 && (size_t)n < errlen) {
		va_start(ap, fmt);
		(void)vsnprintf(err + n, errlen - (size_t)n, fmt, ap);
		va_end(ap);
	}
	return (-1);
}

/* An event's anchor and tag, which a VM's config never has: why, or NULL. */
static const char *
ev_plain(const yaml_event_t *ev)
{
	const yaml_char_t	*anchor = NULL, *tag = NULL;

	switch (ev->type) {
	case YAML_SCALAR_EVENT:
		anchor = ev->data.scalar.anchor;
		tag = ev->data.scalar.tag;
		if (ev->data.scalar.style == YAML_LITERAL_SCALAR_STYLE ||
		    ev->data.scalar.style == YAML_FOLDED_SCALAR_STYLE)
			return ("a block scalar");
		break;
	case YAML_SEQUENCE_START_EVENT:
		anchor = ev->data.sequence_start.anchor;
		tag = ev->data.sequence_start.tag;
		break;
	case YAML_MAPPING_START_EVENT:
		anchor = ev->data.mapping_start.anchor;
		tag = ev->data.mapping_start.tag;
		break;
	case YAML_ALIAS_EVENT:
		return ("an alias");
	default:
		break;
	}
	if (anchor != NULL)
		return ("an anchor");
	if (tag != NULL)
		return ("a tag");
	return (NULL);
}

/* A key's words: [A-Za-z0-9][A-Za-z0-9_-]*, VM_KEY_MAX at most.  1 or 0. */
static int
key_ok(const char *k, size_t n)
{
	size_t	i;

	if (n == 0 || n > VM_KEY_MAX || k[0] == '-' || k[0] == '_')
		return (0);
	for (i = 0; i < n; i++)
		if (!((k[i] >= 'a' && k[i] <= 'z') ||
		    (k[i] >= 'A' && k[i] <= 'Z') ||
		    (k[i] >= '0' && k[i] <= '9') || k[i] == '-' || k[i] == '_'))
			return (0);
	return (1);
}

/* Does a value name one of the tool's ids (id=swm*, a word of its own)? */
static int
id_reserved(const char *v, size_t n)
{
	size_t	i, m = sizeof(VM_ID_RESERVED) - 1;

	for (i = 0; i + m <= n; i++)
		if ((i == 0 || v[i - 1] == ',') &&
		    memcmp(v + i, VM_ID_RESERVED, m) == 0)
			return (1);
	return (0);
}

/*
 * A VM_VERSION_KEY's value v (n bytes, item 1 a list's): 0, a version of
 * 0 to vmax, its kind's newest (sv_kind's version); 1 not a number; 2 a
 * newer one.
 */
static int
version_bad(const char *v, size_t n, int item, int vmax)
{
	size_t	i;
	int	ver = 0;

	if (item || n == 0)
		return (1);
	for (i = 0; i < n; i++) {
		if (v[i] < '0' || v[i] > '9')
			return (1);
		if (ver <= vmax)
			ver = ver * 10 + (v[i] - '0');
	}
	return (ver > vmax ? 2 : 0);
}

/*
 * A value's taker: key's value v, n bytes and NUL ended, NULL for a bare
 * flag; item 1 for a list's item, 0 for a scalar.  NULL, or why it is
 * not taken.
 */
typedef const char	*(*conf_fn)(void *arg, const char *key, const char *v,
			    size_t n, int item);

/*
 * One value: a scalar's, NULL for a plain empty one (a bare flag), to fn;
 * a version past vmax refused.  0, or -1 said.
 */
static int
option(conf_fn fn, void *arg, const char *key, const yaml_event_t *ev,
    int item, int vmax, const char *file, char *err, size_t errlen)
{
	const char	*v = (const char *)ev->data.scalar.value, *why;
	size_t		 n = ev->data.scalar.length;
	int		 vb;

	if (memchr(v, '\0', n) != NULL)
		return (bad(err, errlen, file, ev->start_mark.line,
		    "%s: a NUL in its value", key));
	if (id_reserved(v, n))
		return (bad(err, errlen, file, ev->start_mark.line,
		    "%s: ids swm* are the tool's", key));
	if (strcmp(key, VM_VERSION_KEY) == 0 && (vb = version_bad(v, n, item,
	    vmax)) != 0)
		return (bad(err, errlen, file, ev->start_mark.line, vb == 1 ?
		    "%s: not a number" : "%s: a newer swmtool's format; this "
		    "one reads 0 to %d", key, vmax));
	if (n == 0 && ev->data.scalar.style == YAML_PLAIN_SCALAR_STYLE)
		v = NULL;
	if ((why = fn(arg, key, v, n, item)) != NULL)
		return (bad(err, errlen, file, ev->start_mark.line, "%s: %s",
		    key, why));
	return (0);
}

/* qemu's words: the argv, snapshot seen, the console's kind, NICs. */
struct argv_take {
	struct vm_argv	*a;
	int		*snapshot;
	int		 serial;
	int		 nics;
	char		 why[128];
};

/* A NIC, VM_NIC_KEY's item v: its -netdev and -device (vm_nic_words). */
static const char *
nic_take(struct argv_take *t, const char *v)
{
	struct vm_nic	n;
	char		nd[VM_NIC_STR], dev[VM_NIC_STR];

	if (v == NULL)
		return ("empty");
	if (t->nics == VM_NICS_MAX)
		return ("too many NICs");
	if (vm_nic_parse(v, &n, t->why, sizeof(t->why)) != 0)
		return (t->why);
	n.i = t->nics++;
	vm_nic_words(&n, nd, sizeof(nd), dev, sizeof(dev));
	if (argv_word(t->a, "-netdev") != 0 || argv_word(t->a, nd) != 0 ||
	    argv_word(t->a, "-device") != 0 || argv_word(t->a, dev) != 0)
		return ("too many words");
	return (NULL);
}

/*
 * -key and its value, the tool's own keys (vm_tool_keys) none of
 * qemu's, a NIC qemu's words of it (nic_take).
 */
static const char *
argv_take(void *arg, const char *key, const char *v, size_t n, int item)
{
	struct argv_take	*t = arg;
	char			 flag[VM_KEY_MAX + 2];
	size_t			 i;

	(void)item;
	for (i = 0; vm_create_keys[i] != NULL; i++)
		if (strcmp(key, vm_create_keys[i]) == 0)
			return ("vm create's, not a VM's");
	if (strcmp(key, "console") == 0) {
		if (v == NULL || (strcmp(v, "serial") != 0 &&
		    strcmp(v, "virtio") != 0))
			return ("serial or virtio");
		t->serial = strcmp(v, "serial") == 0;
		return (NULL);
	}
	if (strcmp(key, VM_FWD_KEY) == 0)
		return (fwd_take(v));
	if (strcmp(key, VM_NIC_KEY) == 0)
		return (nic_take(t, v));
	for (i = 0; vm_tool_keys[i] != NULL; i++)
		if (strcmp(key, vm_tool_keys[i]) == 0)
			return (NULL);
	if (v != NULL && vm_nic_id(v))
		return ("ids n<digits> are the tool's NICs'");
	/* A chardev's mon: muxes the monitor, HMP, onto it. */
	if (v != NULL && strncmp(v, "mon:", 4) == 0)
		return ("mon:, a monitor, the tool's");
	if (strcmp(key, "snapshot") == 0)
		*t->snapshot = 1;
	(void)snprintf(flag, sizeof(flag), "-%s", key);
	if (argv_add(t->a, flag, strlen(flag)) != 0 ||
	    (v != NULL && argv_add(t->a, v, n) != 0))
		return ("too many words");
	return (NULL);
}

/*
 * The YAML in buf, each value to fn with its key, in order; a key of
 * reserved's refused, a version past vmax too.  0, or -1 with
 * "file:line: why" in err.
 */
static int
conf_walk(const char *file, const void *buf, size_t len, int vmax,
    const char *const *reserved, conf_fn fn, void *arg, char *err,
    size_t errlen)
{
	yaml_parser_t	 p;
	yaml_event_t	 ev;
	enum {
		AT_STREAM, AT_DOC, AT_MAP, AT_KEY, AT_VALUE, AT_LIST,
		AT_DOC_END, AT_END, AT_DONE
	}		 at = AT_STREAM;
	char		 key[VM_KEY_MAX + 1], *keys[VM_KEYS_MAX];
	const char	*why;
	size_t		 nkeys = 0, items = 0, i, n;
	int		 rc = -1;

	if (len > VM_CONF_MAX)
		return (bad(err, errlen, file, 0, "over %d bytes",
		    VM_CONF_MAX));
	if (!yaml_parser_initialize(&p))
		return (bad(err, errlen, file, 0, "no memory"));
	yaml_parser_set_input_string(&p, buf, len);
	key[0] = '\0';
	while (at != AT_DONE) {
		if (!yaml_parser_parse(&p, &ev)) {
			(void)bad(err, errlen, file, p.problem_mark.line,
			    "%s", p.problem != NULL ? p.problem :
			    "not YAML");
			goto out;
		}
		if ((why = ev_plain(&ev)) != NULL) {
			(void)bad(err, errlen, file, ev.start_mark.line,
			    "%s", why);
			goto next_out;
		}
		switch (at) {
		case AT_STREAM:
			if (ev.type != YAML_STREAM_START_EVENT)
				goto unexpected;
			at = AT_DOC;
			break;
		case AT_DOC:
			if (ev.type == YAML_STREAM_END_EVENT) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "empty");
				goto next_out;
			}
			if (ev.type != YAML_DOCUMENT_START_EVENT)
				goto unexpected;
			if (ev.data.document_start.version_directive !=
			    NULL || ev.data.document_start.tag_directives.start
			    != ev.data.document_start.tag_directives.end) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "a directive");
				goto next_out;
			}
			at = AT_MAP;
			break;
		case AT_MAP:
			if (ev.type != YAML_MAPPING_START_EVENT) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "not a map");
				goto next_out;
			}
			at = AT_KEY;
			break;
		case AT_KEY:
			if (ev.type == YAML_MAPPING_END_EVENT) {
				at = AT_DOC_END;
				break;
			}
			if (ev.type != YAML_SCALAR_EVENT ||
			    ev.data.scalar.style != YAML_PLAIN_SCALAR_STYLE ||
			    !key_ok((char *)ev.data.scalar.value,
			    ev.data.scalar.length)) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "not an option name");
				goto next_out;
			}
			n = ev.data.scalar.length;
			memcpy(key, ev.data.scalar.value, n);
			key[n] = '\0';
			for (i = 0; reserved[i] != NULL; i++)
				if (strcmp(key, reserved[i]) == 0) {
					(void)bad(err, errlen, file,
					    ev.start_mark.line,
					    "%s: the tool's", key);
					goto next_out;
				}
			for (i = 0; i < nkeys; i++)
				if (strcmp(key, keys[i]) == 0) {
					(void)bad(err, errlen, file,
					    ev.start_mark.line,
					    "%s: twice", key);
					goto next_out;
				}
			if (nkeys == VM_KEYS_MAX ||
			    (keys[nkeys] = strdup(key)) == NULL) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "too many options");
				goto next_out;
			}
			nkeys++;
			at = AT_VALUE;
			break;
		case AT_VALUE:
			if (ev.type == YAML_SCALAR_EVENT) {
				if (option(fn, arg, key, &ev, 0, vmax, file, err,
				    errlen) != 0)
					goto next_out;
				at = AT_KEY;
			} else if (ev.type == YAML_SEQUENCE_START_EVENT) {
				items = 0;
				at = AT_LIST;
			} else {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "%s: map under it",
				    key);
				goto next_out;
			}
			break;
		case AT_LIST:
			if (ev.type == YAML_SEQUENCE_END_EVENT) {
				if (items == 0) {
					(void)bad(err, errlen, file,
					    ev.start_mark.line,
					    "%s: an empty list", key);
					goto next_out;
				}
				at = AT_KEY;
			} else if (ev.type == YAML_SCALAR_EVENT) {
				if (option(fn, arg, key, &ev, 1, vmax, file, err,
				    errlen) != 0)
					goto next_out;
				items++;
			} else {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "%s: a %s in its list",
				    key, ev.type == YAML_MAPPING_START_EVENT ?
				    "map" : "list");
				goto next_out;
			}
			break;
		case AT_DOC_END:
			if (ev.type != YAML_DOCUMENT_END_EVENT)
				goto unexpected;
			at = AT_END;
			break;
		case AT_END:
			if (ev.type != YAML_STREAM_END_EVENT) {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "a second document");
				goto next_out;
			}
			at = AT_DONE;
			break;
		case AT_DONE:
			break;
		}
		yaml_event_delete(&ev);
		continue;
unexpected:
		(void)bad(err, errlen, file, ev.start_mark.line, "not a map");
next_out:
		yaml_event_delete(&ev);
		goto out;
	}
	rc = 0;
out:
	for (i = 0; i < nkeys; i++)
		free(keys[i]);
	yaml_parser_delete(&p);
	return (rc);
}

int
vm_conf_parse(const char *file, const void *buf, size_t len,
    struct vm_argv *a, int *snapshot, char *err, size_t errlen)
{
	struct argv_take	t = { a, snapshot, 0, 0, "" };

	*snapshot = 0;
	return (conf_walk(file, buf, len, VM_VERSION, vm_reserved, argv_take,
	    &t, err, errlen));
}

void
vm_map_free(struct vm_map *m)
{
	size_t	i, j;

	for (i = 0; i < m->n; i++) {
		for (j = 0; j < m->o[i].n; j++)
			free(m->o[i].v[j]);
		free(m->o[i].v);
		free(m->o[i].key);
	}
	free(m->o);
	m->o = NULL;
	m->n = 0;
}

struct vm_opt *
vm_map_get(const struct vm_map *m, const char *key)
{
	size_t	i;

	for (i = 0; i < m->n; i++)
		if (strcmp(m->o[i].key, key) == 0)
			return (&m->o[i]);
	return (NULL);
}

/* key's values gone, key kept (or added, last, with none).  NULL: memory. */
static struct vm_opt *
map_clear(struct vm_map *m, const char *key)
{
	struct vm_opt	*o;
	size_t		 j;

	if ((o = vm_map_get(m, key)) != NULL) {
		for (j = 0; j < o->n; j++)
			free(o->v[j]);
		o->n = 0;
		o->list = 0;
		return (o);
	}
	if ((o = reallocarray(m->o, m->n + 1, sizeof(*o))) == NULL)
		return (NULL);
	m->o = o;
	o += m->n;
	memset(o, 0, sizeof(*o));
	if ((o->key = strdup(key)) == NULL)
		return (NULL);
	m->n++;
	return (o);
}

void
vm_map_del(struct vm_map *m, const char *key)
{
	struct vm_opt	*o;
	size_t		 i;

	if ((o = map_clear(m, key)) == NULL)
		return;
	free(o->v);
	free(o->key);
	i = (size_t)(o - m->o);
	memmove(o, o + 1, (m->n - i - 1) * sizeof(*o));
	m->n--;
}

/* v (n bytes; NULL a bare flag) after o's values.  0, or -1: memory. */
static int
opt_add(struct vm_opt *o, const char *v, size_t n)
{
	char	**nv, *s = NULL;

	if (v != NULL && (s = strndup(v, n)) == NULL)
		return (-1);
	if ((nv = reallocarray(o->v, o->n + 1, sizeof(*nv))) == NULL) {
		free(s);
		return (-1);
	}
	o->v = nv;
	o->v[o->n++] = s;
	return (0);
}

int
vm_map_add(struct vm_map *m, const char *key, const char *v)
{
	struct vm_opt	*o;

	if ((o = vm_map_get(m, key)) == NULL &&
	    (o = map_clear(m, key)) == NULL)
		return (-1);
	return (opt_add(o, v, v != NULL ? strlen(v) : 0));
}

/* A fragment's merge: its map, and its key now (its first value clears). */
struct map_take {
	struct vm_map	*m;
	char		 key[VM_KEY_MAX + 1];
};

int
vm_version_set(struct vm_map *m, int v)
{
	char	s[16];

	(void)snprintf(s, sizeof(s), "%d", v);
	vm_map_del(m, VM_VERSION_KEY);
	return (vm_map_add(m, VM_VERSION_KEY, s));
}

static const char *
map_take(void *arg, const char *key, const char *v, size_t n, int item)
{
	struct map_take	*t = arg;
	struct vm_opt	*o;

	if (strcmp(key, t->key) != 0) {
		if (map_clear(t->m, key) == NULL)
			return ("no memory");
		(void)strlcpy(t->key, key, sizeof(t->key));
	}
	if ((o = vm_map_get(t->m, key)) == NULL || opt_add(o, v, n) != 0)
		return ("no memory");
	o->list = item;
	return (NULL);
}

int
vm_map_merge(struct vm_map *m, const char *file, const void *buf,
    size_t len, int vmax, char *err, size_t errlen)
{
	struct map_take	t;

	t.m = m;
	t.key[0] = '\0';
	return (conf_walk(file, buf, len, vmax, vm_reserved, map_take, &t,
	    err, errlen));
}

/*
 * A value plain in YAML as it is: a letter, digit, '/' or '.' first, then
 * those or = , _ + : - alone, no ':' last.  Else double-quoted.
 */
static int
plain_ok(const char *v)
{
	size_t	i, n = strlen(v);

	if (n == 0 || !(isalnum((unsigned char)v[0]) || v[0] == '/' ||
	    v[0] == '.') || v[n - 1] == ':')
		return (0);
	for (i = 0; i < n; i++)
		if (!isalnum((unsigned char)v[i]) &&
		    strchr("/.=,_+:-", v[i]) == NULL)
			return (0);
	return (1);
}

/* v as a YAML scalar to f: plain, or double-quoted and escaped. */
static void
emit_value(FILE *f, const char *v)
{
	const unsigned char	*s;

	if (plain_ok(v)) {
		(void)fputs(v, f);
		return;
	}
	(void)fputc('"', f);
	for (s = (const unsigned char *)v; *s != '\0'; s++) {
		if (*s == '"' || *s == '\\')
			(void)fprintf(f, "\\%c", *s);
		else if (*s < 0x20 || *s == 0x7f)
			(void)fprintf(f, "\\x%02x", *s);
		else
			(void)fputc(*s, f);
	}
	(void)fputc('"', f);
}

char *
vm_map_yaml(const struct vm_map *m, const char *head)
{
	FILE	*f;
	char	*b = NULL;
	size_t	 len, i, j;

	if ((f = open_memstream(&b, &len)) == NULL)
		return (NULL);
	if (head != NULL)
		(void)fputs(head, f);
	for (i = 0; i < m->n; i++) {
		(void)fprintf(f, "%s:", m->o[i].key);
		for (j = 0; j < m->o[i].n; j++) {
			if (m->o[i].n > 1 || m->o[i].list)
				(void)fputs("\n  -", f);
			if (m->o[i].v[j] != NULL) {
				(void)fputc(' ', f);
				emit_value(f, m->o[i].v[j]);
			}
		}
		(void)fputc('\n', f);
	}
	if (ferror(f) != 0) {
		(void)fclose(f);
		free(b);
		return (NULL);
	}
	if (fclose(f) != 0) {
		free(b);
		return (NULL);
	}
	return (b);
}

void
vm_yaml_head(const char *buf, size_t len, char *head, size_t n)
{
	size_t	hn;

	head[0] = '\0';
	if (len > 0 && buf[0] == '#' && (hn = strcspn(buf, "\n")) < len &&
	    hn + 2 <= n) {
		memcpy(head, buf, hn + 1);
		head[hn + 1] = '\0';
	}
}

int
vm_argv_make(const char *qemu, const char *name, int temp, const char *file,
    const void *buf, size_t len, struct vm_argv *a, int *snapshot,
    char *err, size_t errlen)
{
	struct vm_argv		y = { NULL, 0, 0 };
	struct argv_take	t = { &y, snapshot, 0, 0, "" };
	char			w[3][160];
	size_t			i;
	int			rc = -1;

	if (!vm_name_ok(name)) {
		(void)snprintf(err, errlen, "%s: not a VM name", name);
		return (-1);
	}
	/* The YAML first: its console key picks the tool's console. */
	*snapshot = 0;
	if (conf_walk(file, buf, len, VM_VERSION, vm_reserved, argv_take, &t,
	    err, errlen) != 0)
		goto out;
	(void)snprintf(w[0], sizeof(w[0]), "%s,process=vm-%s,debug-threads=on",
	    name, name);
	(void)snprintf(w[1], sizeof(w[1]),
	    "unix:" VM_RUN "/%s/qmp,server=on,wait=off", name);
	(void)snprintf(w[2], sizeof(w[2]), "socket,id=swmcon,path=" VM_RUN
	    "/%s/console,server=on,wait=off", name);
	if (argv_word(a, qemu) != 0 || argv_word(a, "-name") != 0 ||
	    argv_word(a, w[0]) != 0 || argv_word(a, "-sandbox") != 0 ||
	    argv_word(a, VM_SANDBOX) != 0 || argv_word(a, "-qmp") != 0 ||
	    argv_word(a, w[1]) != 0 || argv_word(a, "-chardev") != 0 ||
	    argv_word(a, w[2]) != 0) {
		(void)snprintf(err, errlen, "no memory");
		goto out;
	}
	/* A serial port (COM1), or a virtconsole (hvc0). */
	if (t.serial ? argv_word(a, "-serial") != 0 ||
	    argv_word(a, "chardev:swmcon") != 0 :
	    argv_word(a, "-device") != 0 ||
	    argv_word(a, "virtio-serial,id=swmconbus") != 0 ||
	    argv_word(a, "-device") != 0 ||
	    argv_word(a, "virtconsole,chardev=swmcon,id=swmcon0,"
	    "bus=swmconbus.0") != 0) {
		(void)snprintf(err, errlen, "no memory");
		goto out;
	}
	for (i = 0; i < y.n; i++)
		if (argv_word(a, y.v[i]) != 0) {
			(void)snprintf(err, errlen, "%s: too many words", file);
			goto out;
		}
	if (temp && !*snapshot && argv_word(a, "-snapshot") != 0) {
		(void)snprintf(err, errlen, "%s: too many words", file);
		goto out;
	}
	rc = 0;
out:
	vm_argv_free(&y);
	return (rc);
}

/* Two hex digits at s into *b: 0, or -1. */
static int
hex2(const char *s, uint8_t *b)
{
	int	i, d;

	*b = 0;
	for (i = 0; i < 2; i++) {
		if (s[i] >= '0' && s[i] <= '9')
			d = s[i] - '0';
		else if (s[i] >= 'a' && s[i] <= 'f')
			d = s[i] - 'a' + 10;
		else if (s[i] >= 'A' && s[i] <= 'F')
			d = s[i] - 'A' + 10;
		else
			return (-1);
		*b = (uint8_t)(*b << 4 | d);
	}
	return (0);
}

/*
 * A MAC at s as qemu takes it, six pairs of hex digits, a ':' or '-'
 * between, its end the word's or a ','.  0, or -1.
 */
int
vm_mac_parse(const char *s, uint8_t mac[VM_MAC_LEN])
{
	int	i;

	for (i = 0; i < VM_MAC_LEN; i++, s += 3)
		if (hex2(s, &mac[i]) != 0 || (i < VM_MAC_LEN - 1 ?
		    s[2] != ':' && s[2] != '-' : s[2] != ',' && s[2] != '\0'))
			return (-1);
	return (0);
}

/*
 * ct's keys: one value each, but init's, bind's and a bridged net's (its
 * NICs, their macs); no qemu option.
 */
static const char *const	ct_keys[] = {
	"init", "memory", "cpus", "pids", "net", "mac", "lan0", "bind",
	VM_FWD_KEY, VM_VERSION_KEY, NULL
};

/* No key is ct's own past its keys: none reserved but by name. */
static const char *const	ct_reserved[] = { NULL };

/*
 * init's words, after the ones before: a list's item one word whole, a
 * scalar split at blanks.  NULL, or why.
 */
static const char *
ct_words(struct ct_conf *c, const char *v, int item)
{
	const char	*s, *e;
	size_t		 i;

	for (i = 0; c->init[i] != NULL; i++)
		;
	if (item) {
		if (i == CT_ARGS_MAX)
			return ("over " CT_ARGS_MAX_S " words");
		return ((c->init[i] = strdup(v)) == NULL ? "no memory" : NULL);
	}
	for (s = v; *s != '\0'; s = e) {
		s += strspn(s, " \t");
		if (*s == '\0')
			break;
		e = s + strcspn(s, " \t");
		if (i == CT_ARGS_MAX)
			return ("over " CT_ARGS_MAX_S " words");
		if ((c->init[i++] = strndup(s, (size_t)(e - s))) == NULL)
			return ("no memory");
	}
	return (NULL);
}

int
ct_size(const char *v, int64_t *out)
{
	unsigned long long	 n;
	char			*end;
	int			 shift = 0;

	if (v[0] < '0' || v[0] > '9')
		return (-1);
	errno = 0;
	n = strtoull(v, &end, 10);
	if (errno != 0)
		return (-1);
	if (*end != '\0') {
		if (end[1] != '\0' || (shift = *end == 'K' ? 10 : *end == 'M' ?
		    20 : *end == 'G' ? 30 : *end == 'T' ? 40 : 0) == 0)
			return (-1);
	}
	if (n == 0 || n > (1ULL << 62) >> shift)
		return (-1);
	*out = (int64_t)(n << shift);
	return (0);
}

/* A whole number in [lo, hi].  0, or -1. */
static int
ct_num(const char *v, long long lo, long long hi, long long *out)
{
	char	*end;

	if (v[0] < '0' || v[0] > '9')
		return (-1);
	errno = 0;
	*out = strtoll(v, &end, 10);
	return (errno != 0 || *end != '\0' || *out < lo || *out > hi ? -1 :
	    0);
}

/* A path in the root: absolute, no "." or ".." part, no empty part. */
static int
ct_path_ok(const char *p)
{
	const char	*s, *e;
	size_t		 n;

	if (p[0] != '/' || p[1] == '\0')
		return (0);
	for (s = p + 1; *s != '\0'; s = *e == '/' ? e + 1 : e) {
		e = s + strcspn(s, "/");
		n = (size_t)(e - s);
		if (n == 0 || (n == 1 && s[0] == '.') ||
		    (n == 2 && s[0] == '.' && s[1] == '.'))
			return (0);
		if (*e == '/' && e[1] == '\0')
			return (0);
	}
	return (1);
}

/* p is dir or beneath it (p ct_path_ok's): 1, or 0. */
static int
ct_path_under(const char *p, const char *dir)
{
	size_t	n = strlen(dir);

	return (strncmp(p, dir, n) == 0 && (p[n] == '\0' || p[n] == '/'));
}

const char *const	ct_dev_nodes[] = { "null", "zero", "full", "random",
    "urandom", "tty", NULL };
const char *const	ct_dev_links[][2] = { { "pts/ptmx", "ptmx" },
    { "/proc/self/fd", "fd" }, { "/proc/self/fd/0", "stdin" },
    { "/proc/self/fd/1", "stdout" }, { "/proc/self/fd/2", "stderr" },
    { NULL, NULL } };
const char *const	ct_dev_made[] = {
	[CT_DEV_CONSOLE] = "console",
	[CT_DEV_PTS] = "pts",
	[CT_DEV_SHM] = "shm",
	[CT_DEV_MQUEUE] = "mqueue",
	[CT_DEV_MQUEUE + 1] = NULL
};

/* Is path, under /dev, one of pid 1's own or beneath one?  1 or 0. */
static int
ct_dev_own(const char *path)
{
	char	d[PATH_MAX];
	size_t	i;

	for (i = 0; ct_dev_nodes[i] != NULL; i++) {
		(void)snprintf(d, sizeof(d), "/dev/%s", ct_dev_nodes[i]);
		if (ct_path_under(path, d))
			return (1);
	}
	for (i = 0; ct_dev_links[i][0] != NULL; i++) {
		(void)snprintf(d, sizeof(d), "/dev/%s", ct_dev_links[i][1]);
		if (ct_path_under(path, d))
			return (1);
	}
	for (i = 0; ct_dev_made[i] != NULL; i++) {
		(void)snprintf(d, sizeof(d), "/dev/%s", ct_dev_made[i]);
		if (ct_path_under(path, d))
			return (1);
	}
	return (0);
}

/* host:path[:ro], each absolute, path a path in the root.  NULL, or why. */
static const char *
ct_bind_take(struct ct_conf *c, const char *v)
{
	struct ct_bind	*b;
	char		*w, *host, *path, *ro;

	if (c->nbind == CT_BINDS_MAX)
		return ("over " CT_BINDS_MAX_S " binds");
	if ((w = strdup(v)) == NULL)
		return ("no memory");
	host = w;
	path = strchr(w, ':');
	ro = path != NULL ? strchr(path + 1, ':') : NULL;
	if (path != NULL)
		*path++ = '\0';
	if (ro != NULL)
		*ro++ = '\0';
	if (path == NULL || !ct_path_ok(host) || !ct_path_ok(path) ||
	    (ro != NULL && strcmp(ro, "ro") != 0)) {
		free(w);
		return ("host:path or host:path:ro, each absolute, no . or ..");
	}
	/*
	 * The kernel's own trees in the root are pid 1's mounts alone; under
	 * /dev, a device node, its host side a character device (bind_host).
	 */
	if (ct_path_under(path, "/proc") || ct_path_under(path, "/sys") ||
	    strcmp(path, "/dev") == 0) {
		free(w);
		return ("/dev, or a path under /proc or /sys: the kernel's");
	}
	if (ct_dev_own(path)) {
		free(w);
		return ("a node pid 1 lays in /dev itself");
	}
	b = &c->bind[c->nbind];
	if ((b->host = strdup(host)) == NULL ||
	    (b->path = strdup(path)) == NULL) {
		free(b->host);
		b->host = NULL;
		free(w);
		return ("no memory");
	}
	b->ro = ro != NULL;
	b->dev = ct_path_under(path, "/dev");
	c->nbind++;
	free(w);
	return (NULL);
}

/*
 * One dotted IPv4 unicast address, host order: none of 0/8 (this host),
 * 127/8 (loopback), 224/4 (multicast) or 240/4 (reserved, broadcast).
 * 0, or -1.
 */
static int
ct_ip(const char *w, uint32_t *a)
{
	struct in_addr	in;
	uint32_t	h;

	if (inet_pton(AF_INET, w, &in) != 1)
		return (-1);
	h = ntohl(in.s_addr);
	if ((h >> 24) == 0 || (h >> 24) == 127 || (h >> 28) >= 0xe)
		return (-1);
	*a = h;
	return (0);
}

const char *
ct_lan_parse(const char *v, struct ct_lan *l)
{
	static const char	why[] = "<addr>/<bits> via <gateway>, then "
	    "dns <addr> if it names its resolver; or dhcp";
	const char		*bad;
	char			b[128], *w[6], *p, *last, *slash;
	long long		bits;
	size_t			n = 0;

	memset(l, 0, sizeof(*l));
	if (strcmp(v, "dhcp") == 0) {
		l->dhcp = 1;
		return (NULL);
	}
	if (strlcpy(b, v, sizeof(b)) >= sizeof(b))
		return (why);
	for (p = strtok_r(b, " \t", &last); p != NULL && n < 6;
	    p = strtok_r(NULL, " \t", &last))
		w[n++] = p;
	if ((n != 3 && n != 5) || strcmp(w[1], "via") != 0 ||
	    (n == 5 && strcmp(w[3], "dns") != 0) ||
	    (slash = strchr(w[0], '/')) == NULL)
		return (why);
	*slash++ = '\0';
	if (ct_num(slash, 8, 30, &bits) != 0 || ct_ip(w[0], &l->addr) != 0 ||
	    ct_ip(w[2], &l->gw) != 0 || (n == 5 && ct_ip(w[4], &l->dns) != 0)) {
		memset(l, 0, sizeof(*l));
		return (why);
	}
	l->bits = (int)bits;
	if ((bad = ct_lan_ok(l)) != NULL)
		memset(l, 0, sizeof(*l));
	return (bad);
}

const char *
ct_lan_ok(const struct ct_lan *l)
{
	uint32_t	mask = ~0U << (32 - l->bits);

	/*
	 * An address of its own and a gateway on its subnet, neither the
	 * subnet's own address nor its broadcast, and not each other.
	 */
	if ((l->addr & ~mask) == 0 || (l->addr & ~mask) == ~mask ||
	    (l->gw & ~mask) == 0 || (l->gw & ~mask) == ~mask ||
	    (l->gw & mask) != (l->addr & mask) || l->gw == l->addr)
		return ("an address of its subnet, the gateway on it");
	/* The LAN's, never the bridges' block: those subnets are byol's. */
	if ((l->addr & VM_BR_BLOCK_MASK) == VM_BR_BLOCK ||
	    (l->gw & VM_BR_BLOCK_MASK) == VM_BR_BLOCK)
		return ("an address of the LAN's, not the bridges' block, "
		    VM_BR_BLOCK_STR);
	return (NULL);
}

void
ct_lan_str(const struct ct_lan *l, char *b, size_t n)
{
	struct in_addr	a, g, d;
	char		as[INET_ADDRSTRLEN], gs[INET_ADDRSTRLEN];
	char		ds[INET_ADDRSTRLEN];

	if (l->dhcp) {
		(void)strlcpy(b, "dhcp", n);
		return;
	}
	a.s_addr = htonl(l->addr);
	g.s_addr = htonl(l->gw);
	d.s_addr = htonl(l->dns);
	(void)inet_ntop(AF_INET, &a, as, sizeof(as));
	(void)inet_ntop(AF_INET, &g, gs, sizeof(gs));
	(void)inet_ntop(AF_INET, &d, ds, sizeof(ds));
	(void)snprintf(b, n, "%s/%d via %s%s%s", as, l->bits, gs,
	    l->dns != 0 ? " dns " : "", l->dns != 0 ? ds : "");
}

/*
 * ct_take's: the config; net's values seen, a scalar's (one) or a
 * list's; the macs, in their order, matched to the NICs at the end.
 */
struct ct_take {
	struct ct_conf	*c;
	int		 net;
	int		 net_scalar;
	uint8_t		 mac[CT_NICS_MAX][VM_MAC_LEN];
};

/* A NIC's place: lan0 0, vm_brs[i] 1 + i; -1 no bridge's. */
static int
ct_nic_rank(const char *br)
{
	const struct net_nat_br	*b;

	if (strcmp(br, "lan0") == 0)
		return (0);
	return ((b = vm_br_named(br)) != NULL ? 1 + (int)(b - vm_brs) : -1);
}

/* net's value v (item: a list's): none, host, or a bridge's NIC. */
static const char *
ct_net_take(struct ct_take *t, const char *v, int item)
{
	struct ct_conf	*c = t->c;
	int		 r;

	if (t->net_scalar || (t->net > 0 && !item))
		return ("one value, or a list of lan0," VM_BR_NAMES);
	t->net++;
	t->net_scalar = !item;
	if (strcmp(v, "none") == 0 || strcmp(v, "host") == 0) {
		if (item)
			return ("none and host: not in a list");
		c->net = strcmp(v, "none") == 0 ? CT_NET_NONE : CT_NET_HOST;
		return (NULL);
	}
	if ((r = ct_nic_rank(v)) < 0)
		return ("none, host, or one of lan0," VM_BR_NAMES);
	/* lan0's first, eth0, as a VM's n0; the bridges in their order. */
	if (c->nnic == CT_NICS_MAX || (c->nnic > 0 &&
	    ct_nic_rank(c->nic[c->nnic - 1].br) >= r))
		return ("lan0, then " VM_BR_NAMES ", each once");
	c->net = CT_NET_BRIDGE;
	(void)strlcpy(c->nic[c->nnic++].br, v, sizeof(c->nic[0].br));
	return (NULL);
}

static const char *
ct_take(void *arg, const char *key, const char *v, size_t n, int item)
{
	struct ct_take			*t = arg;
	struct ct_conf			*c = t->c;
	const struct net_nat_br		*b = NULL;
	const char			*why;
	long long			 x;
	uint8_t				*m;
	size_t				 i;

	(void)n;
	for (i = 0; ct_keys[i] != NULL; i++)
		if (strcmp(key, ct_keys[i]) == 0)
			break;
	if (ct_keys[i] == NULL && (b = vm_br_named(key)) == NULL)
		return ("not a container's key");
	/* Its format: option checked it. */
	if (strcmp(key, VM_VERSION_KEY) == 0)
		return (NULL);
	if (v == NULL)
		return ("a value");
	if (strcmp(key, "init") == 0)
		return (ct_words(c, v, item));
	if (strcmp(key, "bind") == 0)
		return (ct_bind_take(c, v));
	if (strcmp(key, VM_FWD_KEY) == 0) {
		if ((why = fwd_take(v)) != NULL)
			return (why);
		if (c->nfwd == CT_FWD_MAX)
			return ("over " CT_FWD_MAX_S " forwards");
		return ((c->fwd[c->nfwd++] = strdup(v)) == NULL ?
		    "no memory" : NULL);
	}
	if (strcmp(key, "memory") == 0)
		return (c->memory != -1 ? "one value" : ct_size(v, &c->memory) !=
		    0 ? "a size: digits, then K, M, G or T" : NULL);
	if (strcmp(key, "cpus") == 0) {
		if (c->cpus != 0 || ct_num(v, 1, CT_CPUS_MAX, &x) != 0)
			return ("one number, 1 to " CT_CPUS_MAX_S);
		c->cpus = (int)x;
		return (NULL);
	}
	if (strcmp(key, "pids") == 0) {
		if (c->pids != -1 || ct_num(v, 1, CT_PIDS_MAX, &x) != 0)
			return ("one number, 1 to " CT_PIDS_MAX_S);
		c->pids = x;
		return (NULL);
	}
	/*
	 * The pool's MACs alone, 52:54:00 and three bytes: those three name
	 * the NIC's veths (ct_run.c), unique as the pool's MACs are.
	 */
	if (strcmp(key, "mac") == 0) {
		if (c->nmac == CT_NICS_MAX)
			return ("a mac each NIC");
		m = t->mac[c->nmac++];
		return (strlen(v) != VM_MAC_STR - 1 ||
		    vm_mac_parse(v, m) != 0 || m[0] != 0x52 || m[1] != 0x54 ||
		    m[2] != 0 ?
		    "a MAC of the pool's, 52:54:00:xx:xx:xx" : NULL);
	}
	if (ct_keys[i] == NULL) {
		i = (size_t)(b - vm_brs);
		return (c->nat[i] != 0 ? "one value" : !vm_br_addr_of(b, v,
		    strlen(v), &c->nat[i]) ? "an address of its subnet a "
		    "guest may have" : NULL);
	}
	if (strcmp(key, "lan0") == 0)
		return (CT_LAN_SET(&c->lan) ? "one value" :
		    ct_lan_parse(v, &c->lan));
	return (ct_net_take(t, v, item));
}

/*
 * The NICs' macs and each bridge's address, matched: a mac each NIC,
 * an address of a bridge of vm_brs with a NIC there, none with none.
 * NULL, or why (a bridge's, made in b, n bytes).
 */
static const char *
ct_nics_ok(struct ct_take *t, char *b, size_t n)
{
	struct ct_conf	*c = t->c;
	size_t		 i, j;
	int		 nat, any = 0, lan = 0;

	for (j = 0; j < VM_BRS; j++)
		any |= c->nat[j] != 0;
	/* A user's YAML asks: no mac, no address; vmnat names them. */
	if (c->nnic > 0 && c->nmac == 0 && !any && c->lan.addr == 0) {
		c->asked = 1;
		return (NULL);
	}
	if (c->nmac != c->nnic)
		return ("mac: one each NIC on a bridge, in net's order");
	for (i = 0; i < c->nnic; i++) {
		memcpy(c->nic[i].mac, t->mac[i], VM_MAC_LEN);
		lan |= strcmp(c->nic[i].br, "lan0") == 0;
	}
	for (j = 0; j < VM_BRS; j++) {
		for (i = 0, nat = 0; i < c->nnic; i++)
			nat |= strcmp(c->nic[i].br, vm_brs[j].name) == 0;
		if (nat == (c->nat[j] != 0))
			continue;
		(void)snprintf(b, n, "%s: %s", vm_brs[j].name, nat ?
		    "its address, with a NIC there" : "an address, no NIC "
		    "there");
		return (b);
	}
	if (lan != CT_LAN_SET(&c->lan))
		return (lan ? "lan0: its address, with a NIC there: the host "
		    "sets it now; add lan0: dhcp, or <addr>/<bits> via "
		    "<gateway> [dns <addr>], to the YAML" : "lan0: an address, "
		    "no NIC there");
	return (NULL);
}

void
ct_conf_free(struct ct_conf *c)
{
	size_t	i;

	for (i = 0; c->init[i] != NULL; i++)
		free(c->init[i]);
	for (i = 0; i < c->nfwd; i++)
		free(c->fwd[i]);
	for (i = 0; i < c->nbind; i++) {
		free(c->bind[i].host);
		free(c->bind[i].path);
	}
	memset(c, 0, sizeof(*c));
}

/*
 * A container's init is no box's: /sbin/init and runit's stages mount,
 * set the clock and the keymap, load modules.
 */
static int
ct_init_ok(const char *w)
{
	const char	*b = strrchr(w, '/');

	b = b != NULL ? b + 1 : w;
	if (strcmp(b, "init") == 0 || strcmp(b, "runit") == 0 ||
	    strcmp(b, "runit-init") == 0)
		return (0);
	return (strncmp(w, "/etc/runit/", 11) != 0);
}

int
ct_conf_parse(const char *file, const void *buf, size_t len,
    struct ct_conf *c, char *err, size_t errlen)
{
	static const char *const	 def[] = { CT_INIT, "-P", CT_SVDIR,
	    NULL };
	struct ct_take			 t;
	const char			*why;
	char				 bw[64];
	size_t				 i;

	memset(c, 0, sizeof(*c));
	memset(&t, 0, sizeof(t));
	t.c = c;
	c->memory = c->pids = -1;
	if (conf_walk(file, buf, len, CT_VERSION, ct_reserved, ct_take, &t,
	    err, errlen) != 0) {
		ct_conf_free(c);
		return (-1);
	}
	if ((why = ct_nics_ok(&t, bw, sizeof(bw))) != NULL) {
		(void)snprintf(err, errlen, "%s: %s", file, why);
		ct_conf_free(c);
		return (-1);
	}
	if (c->init[0] == NULL)
		for (i = 0; def[i] != NULL; i++)
			if ((c->init[i] = strdup(def[i])) == NULL) {
				ct_conf_free(c);
				(void)snprintf(err, errlen, "%s: no memory",
				    file);
				return (-1);
			}
	if (c->init[0][0] != '/' || !ct_init_ok(c->init[0])) {
		(void)snprintf(err, errlen, "%s: init: %s: %s", file,
		    c->init[0], c->init[0][0] != '/' ? "not absolute" :
		    "a box's init, not a container's");
		ct_conf_free(c);
		return (-1);
	}
	return (0);
}
