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
 * The options the tool sets itself, and the ids it gives, are refused.
 */

#include "installer/vm.h"

#include <yaml.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The options the tool sets, or that would take qemu from runit. */
static const char *const	vm_reserved[] = {
	"name", "qmp", "qmp-pretty", "monitor", "mon", "daemonize",
	"readconfig", NULL
};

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
 * One option: -key, and a scalar's words after it unless it is a plain
 * empty one, a bare flag.  0, or -1 said.
 */
static int
option(struct vm_argv *a, const char *key, const yaml_event_t *ev,
    const char *file, char *err, size_t errlen)
{
	const char	*v = (const char *)ev->data.scalar.value;
	size_t		 n = ev->data.scalar.length;
	char		 flag[VM_KEY_MAX + 2];

	if (memchr(v, '\0', n) != NULL)
		return (bad(err, errlen, file, ev->start_mark.line,
		    "%s: a NUL in its value", key));
	if (id_reserved(v, n))
		return (bad(err, errlen, file, ev->start_mark.line,
		    "%s: ids swm* are the tool's", key));
	(void)snprintf(flag, sizeof(flag), "-%s", key);
	if (argv_add(a, flag, strlen(flag)) != 0 ||
	    ((n > 0 || ev->data.scalar.style != YAML_PLAIN_SCALAR_STYLE) &&
	    argv_add(a, v, n) != 0))
		return (bad(err, errlen, file, ev->start_mark.line,
		    "%s: too many words", key));
	return (0);
}

int
vm_conf_parse(const char *file, const void *buf, size_t len,
    struct vm_argv *a, int *snapshot, char *err, size_t errlen)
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

	*snapshot = 0;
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
			for (i = 0; vm_reserved[i] != NULL; i++)
				if (strcmp(key, vm_reserved[i]) == 0) {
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
			if (strcmp(key, "snapshot") == 0)
				*snapshot = 1;
			at = AT_VALUE;
			break;
		case AT_VALUE:
			if (ev.type == YAML_SCALAR_EVENT) {
				if (option(a, key, &ev, file, err, errlen) != 0)
					goto next_out;
				at = AT_KEY;
			} else if (ev.type == YAML_SEQUENCE_START_EVENT) {
				items = 0;
				at = AT_LIST;
			} else {
				(void)bad(err, errlen, file,
				    ev.start_mark.line, "%s: a map under it",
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
				if (option(a, key, &ev, file, err, errlen) != 0)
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
vm_argv_make(const char *qemu, const char *name, int temp, const char *file,
    const void *buf, size_t len, struct vm_argv *a, int *snapshot,
    char *err, size_t errlen)
{
	char	w[3][160];

	if (!vm_name_ok(name)) {
		(void)snprintf(err, errlen, "%s: not a VM name", name);
		return (-1);
	}
	(void)snprintf(w[0], sizeof(w[0]), "%s,process=vm-%s,debug-threads=on",
	    name, name);
	(void)snprintf(w[1], sizeof(w[1]),
	    "unix:" VM_RUN "/%s/qmp,server=on,wait=off", name);
	(void)snprintf(w[2], sizeof(w[2]), "socket,id=swmcon,path=" VM_RUN
	    "/%s/console,server=on,wait=off", name);
	if (argv_word(a, qemu) != 0 || argv_word(a, "-name") != 0 ||
	    argv_word(a, w[0]) != 0 || argv_word(a, "-qmp") != 0 ||
	    argv_word(a, w[1]) != 0 || argv_word(a, "-chardev") != 0 ||
	    argv_word(a, w[2]) != 0 || argv_word(a, "-device") != 0 ||
	    argv_word(a, "virtio-serial,id=swmconbus") != 0 ||
	    argv_word(a, "-device") != 0 ||
	    argv_word(a, "virtconsole,chardev=swmcon,id=swmcon0,"
	    "bus=swmconbus.0") != 0) {
		(void)snprintf(err, errlen, "no memory");
		return (-1);
	}
	if (vm_conf_parse(file, buf, len, a, snapshot, err, errlen) != 0)
		return (-1);
	if (temp && !*snapshot && argv_word(a, "-snapshot") != 0) {
		(void)snprintf(err, errlen, "%s: too many words", file);
		return (-1);
	}
	return (0);
}
