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

#ifndef SWMTOOL_SV_H
#define SWMTOOL_SV_H

#include "installer/vm.h"

/*
 * A guest runit runs, one service each (sv.c): a VM (vm.c) or a
 * container (ct.c).  Its YAML is <dir>/<name>.yaml; its sockets are in
 * <run>/<name>; its service is <sv>/<kind>-<name>, linked in <service>;
 * a temporary one is <run>/<name>.sv, linked as <kind>-<name>.temp.  Its
 * log, svlogd's, is <log>/ and its link's name: the two's svlogd never
 * hold one directory's lock at once.
 */
struct sv_kind {
	const char	*kind;		/* "vm", "ct": the command, the prefix */
	const char	*dir;		/* <name>.yaml */
	const char	*run;		/* <name>/, <name>.sv */
	const char	*sv;		/* /etc/sv */
	const char	*service;	/* /var/service */
	const char	*log;		/* /var/log: <kind>-<name>/, svlogd's */
	const char	*swmtool;	/* the swmtool its run file execs */
	int		 term;		/* control/t: swmtool <kind> term */
	int		 finish;	/* finish: swmtool <kind> finish */
	/*
	 * its sockets' owner, name's: root connects with its fs ids; name
	 * NULL, the user every one's run step is (vm top's), if any
	 */
	int		(*user)(const char *, uid_t *, gid_t *);
	int		 version;	/* its YAML's format: the newest read */
};

/* A service's state, from supervise/status. */
struct sv {
	int	up;		/* run or finish, a pid */
	pid_t	pid;
	time_t	since;		/* its last change, unix time */
};

#define SV_PATH		128	/* a guest's paths: its name is VM_NAME_MAX */
#define SV_WAIT_S	15	/* runsvdir's scan is 5 s */

/* swmtool vm's VMs (vm.c). */
extern const struct sv_kind	vm_kind;

/* name's service directory, its link and its down file (temp: its own). */
void	sv_dir(const struct sv_kind *k, char *b, size_t n, const char *name,
	    int temp);
void	sv_link_path(const struct sv_kind *k, char *b, size_t n,
	    const char *name, int temp);
void	sv_down_path(const struct sv_kind *k, char *b, size_t n,
	    const char *name, int temp);

void	sv_nap_ms(long ms);
/* CLOCK_MONOTONIC's now, ms: a deadline's clock. */
long long	sv_now_ms(void);

/*
 * The service at link's state, root's and every user's alike, by one
 * proof: a runsv holds its supervise/ok (sv_supervise_open), and its
 * status, every user's to read, is that runsv's.  0, -1 when no runsv
 * holds it, or -2 (errno) when this user cannot know: a service laid
 * before sv_supervise_open, its ok root's alone.
 */
int	sv_status(const char *link, struct sv *s);

/*
 * The service directory dfd's supervise made, 0755, and its ok, a FIFO
 * 0602, before runsv makes them 0700 and 0600 (runsv keeps both there),
 * and ones there from before set so: its status and pid, runsv's 0644,
 * every user's to read, and its ok every user's to open to write, never
 * to read, so a user's list says what root's does and no user's process
 * holds ok (sv_status); its control and lock, runsv's 0600, root's
 * alone, so no user controls the service.  0, or -1 (errno).
 */
int	sv_supervise_open(int dfd);

/* One control character to the runsv at link.  0, or -1 said. */
int	sv_ctl(const char *link, char c);

/* Wait till the service at link is held (held 1) or let go (0). */
int	sv_wait_held(const char *link, int held, int secs);

/* Wait till the service at link is down.  0, or -1 at secs. */
int	sv_wait_down(const char *link, int secs);

/*
 * Is name up, a service up at either link?  Which: *temp.  1 or 0, or
 * -1 (errno) when neither is up and this user cannot know.
 */
int	sv_up(const struct sv_kind *k, const char *name, int *temp,
	    struct sv *s);

/*
 * name's service laid (temp: its temporary one): its run, `swmtool <kind>
 * run [--temp] <name>`, and its log's, svlogd in <log>/<kind>-<name>; a temporary one's down file and finish, which
 * removes its link; with k->term, control/t, `swmtool <kind> term
 * <name>`, which runsv runs for its TERM; with k->finish, its finish runs
 * `swmtool <kind> finish <name>` each time its run ends.  0, or -1 said.
 */
int	sv_lay(const struct sv_kind *k, const char *name, int temp);

/*
 * name's service laid (temp: its temporary one), linked and told to run
 * (temp: once), name not up before.  0 started, 1 up already (said), or
 * -1 said.
 */
int	sv_start(const struct sv_kind *k, const char *name, int temp);

/* Start name at boot, or not (vm enable, ct enable).  0, or 1 said. */
int	sv_enable(const struct sv_kind *k, const char *name, int on);

/*
 * name's service gone: its link in the service directory, runsv's hold
 * waited out, its directory.  0, or -1 said.
 */
int	sv_remove(const struct sv_kind *k, const char *name);

/* "on", "off", "-" (not linked) or "?" (unreadable): list's boot. */
const char	*sv_boot(const struct sv_kind *k, const char *name);

/* name's state; its run's pid and its service's start, when up. */
enum vm_state	sv_state(const struct sv_kind *k, const char *name,
		    pid_t *pid, time_t *since);

/* k's guests by name, sorted: n in *names (malloc'd), or -1 said. */
int	sv_scan(const struct sv_kind *k, struct vm_name **names);

/*
 * name's YAML, read whole into *buf (malloc'd, NUL ended; vm_file_read),
 * its path in file.  0, or -1: ENOENT unsaid, the rest said.
 */
int	sv_yaml_read(const struct sv_kind *k, const char *name, char **buf,
	    size_t *len, char *file, size_t fn);

/*
 * A unix socket at path, connected (nonblock: SOCK_NONBLOCK); as name's
 * user's fs ids when root (sv.c): path is in a directory that user owns.
 * fd, or -1.
 */
int	sock_open(const char *path, int nonblock,
	    int (*user)(const char *, uid_t *, gid_t *), const char *name);

/* name's console, <run>/<name>/console, on this terminal; Ctrl-] leaves. */
int	sv_console(const struct sv_kind *k, const char *name);

/*
 * fd (a console's socket, a pty's master) relayed to this terminal: in
 * (-1 none) to fd, fd to out, till fd closes or in ends (sv.c).  With
 * SV_RELAY_ESC, Ctrl-] leaves and the relay says so.  0, or 1 said.
 */
#define SV_RELAY_ESC	0x1
int	sv_relay(int fd, const char *name, int in, int out, int flags);

/* user's ids, not root's (ct_user).  0, or -1 said. */
int	sv_user(const char *user, uid_t *uid, gid_t *gid);

/*
 * This process uid's and gid's for good, group its one other (NULL:
 * none): root never again.  0, or -1 said.
 */
int	sv_become(uid_t uid, gid_t gid, const gid_t *group);

/*
 * The mark of a guest whose last stop needed the kill (sv.c): path made,
 * a file of no words (on), or gone (a clean stop).  Said, not failed: a
 * mark is no reason to stop a stop.  sv_killed: list -v's word for it,
 * "kill", "-" none, "?" unread.
 */
void		sv_killed_mark(const char *path, int on);
const char	*sv_killed(const char *path);

#endif /* SWMTOOL_SV_H */
