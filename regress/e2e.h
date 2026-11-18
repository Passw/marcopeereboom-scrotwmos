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

#ifndef REGRESS_E2E_H
#define REGRESS_E2E_H

/*
 * What an end-to-end suite in C needs that a shell had from its tools:
 * a log read by regex, /proc read for a process's parent, ids, caps,
 * argv and sockets, a unix socket's peer, children started dropped and
 * in a netns, links and addresses over rtnetlink, and a supervisor that
 * cleans up whatever way the suite ends.  Linux only; root for most.
 */

#include <sys/types.h>

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

/* CLOCK_MONOTONIC in milliseconds; the clock dhcp_serve stamps with. */
long long	e2e_ms(void);
/* Sleep ms, a signal's flag or not. */
void		e2e_sleep(int);
/* Set by the handlers e2e_signals installs; the waits return on it. */
extern volatile sig_atomic_t	e2e_stop_flag;
/* INT, TERM and HUP set e2e_stop_flag; PIPE is ignored. */
void		e2e_signals(void);

/*
 * The log: a file another process appends to, read as complete lines
 * only, a NUL in it made 0x01 so a regex runs past it.  An offset is a
 * byte offset in the file, and "since" the first byte a count or a find
 * reads.  Patterns are POSIX extended regexes, matched per line.
 */
struct e2e_log {
	char		 path[1024];
	char		*buf;
	size_t		 len;		/* complete lines */
	size_t		 cap;
	size_t		 read;		/* bytes read from the file */
	dev_t		 dev;		/* the file first read */
	ino_t		 ino;
};

int	e2e_log_open(struct e2e_log *, const char *);
void	e2e_log_close(struct e2e_log *);
/*
 * Read what was appended: 0.  A file that cannot be read on (replaced,
 * cut short, past the cap, an error) aborts the run.
 */
int	e2e_log_poll(struct e2e_log *);
size_t	e2e_log_end(struct e2e_log *);
int	e2e_log_count(struct e2e_log *, const char *, size_t);
/* The first match at or past since: its line's offset, or -1. */
long	e2e_log_find(struct e2e_log *, const char *, size_t);
/* The last match at or past since, into buf: 0, or -1 for none. */
int	e2e_log_last(struct e2e_log *, const char *, size_t, char *,
	    size_t);
/* The line at offset, into buf. */
void	e2e_log_line(struct e2e_log *, long, char *, size_t);
/* Wait ms for a match at or past since: its offset, or -1. */
long	e2e_log_wait(struct e2e_log *, const char *, size_t, int);
/* The last n lines matching re past since, indented, on stdout. */
void	e2e_log_show(struct e2e_log *, const char *, size_t, int);
/* Whether one line matches re: 1, 0; a bad pattern aborts. */
int	e2e_match(const char *, const char *);

/*
 * /proc.  A pid that is gone reads as -1 or empty; a read refused is -1
 * with errno EACCES, which a caller counts a failure, never a skip.
 */
pid_t	e2e_ppid(pid_t);
/*
 * The pid here of the process that is nspid in the PID namespace one
 * below this one -- a dom0's, PID 1 of its own (e2e_child init), whose
 * log says pids as it sees them -- by NSpid; 0 for none.  One such
 * namespace at a time.
 */
pid_t	e2e_ns_pid(pid_t);
int	e2e_comm(pid_t, char *, size_t);
int	e2e_exited(pid_t);
/* Field 22 of stat: clock ticks from boot to its start; 0 if gone. */
unsigned long long	e2e_start(pid_t);
/* The argv element after the first one equal to word, into buf. */
int	e2e_argafter(pid_t, const char *, char *, size_t);
/* Whether an argv element is word, whole. */
int	e2e_arghas(pid_t, const char *);
/* Uid and Gid lines, real, effective, saved, fs: 0, or -1. */
int	e2e_ids(pid_t, uid_t [4], gid_t [4]);
/* All eight are id. */
int	e2e_ids_are(pid_t, unsigned int);
/* CapInh, CapPrm, CapEff, CapBnd, CapAmb: 0 when all five parsed. */
int	e2e_caps(pid_t, uint64_t [5]);
/* The socket inode behind fd, or 0. */
unsigned long	e2e_fdino(pid_t, int);
/* The socket inodes pid holds, a multiset, sorted: the count, or -1. */
int	e2e_sockets(pid_t, unsigned long *, int);
/*
 * The pids holding socket inode ino, over every task's fd table,
 * sorted, once each: the count, or -1 (EACCES, or more than max).  A
 * process gone during the walk is not one.
 */
int	e2e_holders(unsigned long, pid_t *, int);
/*
 * The pids holding a VFIO device descriptor of PCI device bdf (its
 * fdinfo's sysfs path), as e2e_holders: the count, or -1.
 */
int	e2e_vfio_holders(const char *, pid_t *, int);
/*
 * The pids holding a descriptor on the file at path, by its inode number
 * in their fdinfo (the file never reached), as e2e_holders.  For a node
 * of one superblock all see, devtmpfs's: another file of that number
 * elsewhere counts too, so a "held by none" never passes wrongly.
 */
int	e2e_ino_holders(const char *, pid_t *, int);
/* Whether holders(ino) is exactly the n pids given, in any order. */
int	e2e_held_by(unsigned long, const pid_t *, int);
/* The pids whose effective uid is uid: the count, or -1. */
int	e2e_uid_procs(uid_t, pid_t *, int);
/* The children of pid: the count, or -1. */
int	e2e_children(pid_t, pid_t *, int);
/* Its descendants, parents first, each one's parent in the second. */
int	e2e_descendants(pid_t, pid_t *, pid_t *, int);
/* A unix socket's peer inode over NETLINK_SOCK_DIAG, or 0. */
unsigned long	e2e_unix_peer(unsigned long);

/*
 * A pid this program did not fork is only a candidate: it is trusted
 * when its parent, comm, uids (all four) and start (after the tick
 * given) are those its role has, read again after a pidfd holds it.
 * The pidfd, or -1.
 */
int	e2e_pid_trust(pid_t, pid_t, const char *, uid_t,
	    unsigned long long);
int	e2e_pidfd(pid_t);
int	e2e_signal(int, int);
/* Wait ms for the process behind a pidfd to end: 0 ended, -1. */
int	e2e_pidfd_wait(int, int);

/*
 * The operator: SUDO_UID and SUDO_GID, and the home getpwuid gives the
 * uid.  0, or -1 when there is none.
 */
struct e2e_op {
	uid_t	uid;
	gid_t	gid;
	char	home[1024];
	char	name[64];
};
int	e2e_operator(struct e2e_op *);

/*
 * The drop: groups cleared, then gid, then uid, all of real, effective
 * and saved; the caps in keep (bits of CAP_*) kept permitted, effective
 * and ambient, every other cleared, and CapEff read back as keep.  0, or
 * -1.  PR_SET_PDEATHSIG is cleared by it: a caller sets it after.
 */
int	e2e_drop(uid_t, gid_t, uint64_t);

/*
 * A child: its netns entered (-1: this one), dropped (drop 0: stays
 * root), PR_SET_PDEATHSIG last, its parent checked, its stdout to out
 * (-1: /dev/null), its stderr to err (0: with stdout), every other fd
 * closed, and exec'd with
 * envp (NULL: an empty one).  With init, it is PID 1 of a PID and a mount
 * namespace of its own, its mounts private, as the appliance's dom0 is
 * the box's PID 1: its parent is none it can see.  The pid, the pidfd in
 * *pfd, or -1 with errno the child's.
 */
struct e2e_child {
	char *const	*argv;
	char *const	*envp;
	int		 netns;
	int		 drop;
	uid_t		 uid;
	gid_t		 gid;
	uint64_t	 keep;
	int		 out;
	int		 err;		/* 0: with out */
	int		 in;		/* -1: /dev/null */
	int		 init;		/* PID 1 of its own namespaces */
};
pid_t	e2e_spawn(const struct e2e_child *, int *);
/* TERM through the pidfd, ms, KILL, and the reap: its status. */
int	e2e_stop(pid_t, int, int);

/*
 * A child as a person at a terminal has it: its stdin, its stdout, or
 * both a pty's slave (E2E_TTY_IN, E2E_TTY_OUT), the other a pipe; argv
 * run by e2e_spawn with envp, else fn(arg) in a fork, its return its
 * exit.  first is typed at once, on the pty or into the pipe (all its
 * stdin then); each of typed once out holds its prompt (asked, with
 * asked_arg: line i's seen; NULL: at once) and, unless shown (prompts
 * shown as typed), the pty's echo is off, as ask_secret's TCSAFLUSH
 * drops what came before; E2E_TTY_INTR among them is a SIGINT.  What stdout wrote in out, NUL-ended, and on outfd (-1 none,
 * a failed write said); stderr in err, else with stdout; what the pty
 * echoed in echo, the echo on at the end echo_on.  Read while it runs,
 * the rest once it ends to its end, at most E2E_TTY_REST_MS more: what
 * it left holding the slave or the pipe keeps them open.  Its exit
 * status, E2E_TTY_LATE at ms (TERM, then KILL) or killed, -1 not run.
 */
#define E2E_TTY_IN	0x1
#define E2E_TTY_OUT	0x2
#define E2E_TTY_INTR	"^C"
#define E2E_TTY_LATE	1000
#define E2E_TTY_REST_MS	2000
struct e2e_tty {
	char *const		*argv;
	char *const		*envp;
	int			(*fn)(void *);
	void			*arg;
	int			 tty;
	const char		*first;
	const char *const	*typed;
	size_t			 ntyped;
	int			(*asked)(const char *, size_t, void *);
	void			*asked_arg;
	int			 shown;
	int			 ms;
	int			 outfd;
	char			*out, *err, *echo;
	size_t			 outcap, errcap, echocap;
	int			 echo_on;
};
int	e2e_tty_run(struct e2e_tty *);

/*
 * Whether uid and gid can read pid's environ: 1 read, 0 EACCES, -1
 * anything else (gone: ENOENT, ESRCH).
 */
int	e2e_uid_reads(pid_t, uid_t, gid_t);
/*
 * The control: a sleep exec'd under uid and gid, read by a second
 * process of those ids: 1 read, 0 EACCES, -1 anything else.
 */
int	e2e_peer_reads(uid_t, gid_t);

/* Netns: the one this thread started in, a new one, entering one. */
int	e2e_ns_base(void);
int	e2e_ns_new(void);
int	e2e_ns_enter(int);

/*
 * Links, in the netns entered.  A veth: name here, its MAC mac (NULL:
 * the kernel's), peer in the netns peer_ns, one RTM_NEWLINK.  An
 * address host order.  0, or -1 with errno.
 */
int	e2e_veth(const char *, const uint8_t *, const char *, int);
/*
 * The same, name at index here, peer at peer_index there (0: the
 * kernel's); the kernel takes a peer's index only beside its own.
 */
int	e2e_veth_at(const char *, int, const char *, int, int);
int	e2e_link_del(const char *);
/* Link name moved into the netns ns, named newname there: one message. */
int	e2e_link_move(const char *, const char *, int);
int	e2e_link_set(const char *, int);
int	e2e_link_exists(const char *);
int	e2e_addr_add(const char *, uint32_t, uint8_t);
/* The address added and the link up. */
int	e2e_addr_up(const char *, uint32_t, uint8_t);
/* One rtnetlink message built by the caller, in the netns entered, acked. */
struct nlbuf;
int	e2e_rtnl(struct nlbuf *);
/* A route to dst/mask via gw, host order, added (1) or deleted (0); a /32
 * a host route. */
int	e2e_route(uint32_t, uint32_t, uint32_t, int);
/* tx checksum, TSO and GSO off, read back off. */
int	e2e_offload_off(const char *);
/* The neighbour entry of addr on name dropped: 0, or -1. */
int	e2e_neigh_del(const char *, uint32_t);
/* Whether addr's entry on name is REACHABLE with lladdr mac. */
int	e2e_neigh_reachable(const char *, uint32_t, const uint8_t *);
/* A VLAN device name, its id on the link lower. */
int	e2e_vlan(const char *, const char *, uint16_t);
/* A UDP socket bound to addr:port, host order (0: any), or -1. */
int	e2e_udp_bound(uint32_t, uint16_t);
/* A UDP datagram to addr:port, from sport (0: the kernel's). */
int	e2e_udp_send(uint32_t, uint16_t, uint16_t);
/* An IPv6 address (16 bytes) on name, no DAD: 0, or -1. */
int	e2e_addr6_add(const char *, const uint8_t *, uint8_t);
/* An IPv6 route to dst/len (len 0: the default) via gw, added. */
int	e2e_route6(const uint8_t *, uint8_t, const uint8_t *);
/* e2e_udp_bound, IPv6 (addr NULL: any), or -1. */
int	e2e_udp6_bound(const uint8_t *, uint16_t);
/* e2e_udp_send, IPv6. */
int	e2e_udp6_send(const uint8_t *, uint16_t, uint16_t);
/* Whether fd is readable within ms: 1, or 0. */
int	e2e_readable(int, int);
/*
 * n UDP datagrams with the forged source src, from the source ports
 * sport, sport + 1, ... to dst:dport, on a raw socket: 0, or -1.
 */
int	e2e_forged(uint32_t, uint16_t, uint32_t, uint16_t, int);
/*
 * An ICMP message of type from src (0: the kernel's pick) to dst on a raw
 * socket, no request before it, its id, sequence and payload from tok: 0,
 * or -1.  Then, on fd, a raw ICMP socket: whether a message of type from
 * src (0: any), tok its payload, arrives within ms -- the payload, not
 * the id: a masquerade draws an echo's id afresh.  1, or 0.
 */
int	e2e_icmp_send(uint8_t, uint32_t, uint32_t, uint32_t);
int	e2e_icmp_wait(int, uint8_t, uint32_t, uint32_t, int);
/*
 * A TCP connect to addr:port for ms: 'R' refused, 'T' timed out, 'C'
 * connected, 'E' anything else (errno kept).
 */
int	e2e_connect(uint32_t, uint16_t, int);

/*
 * A witness on a link, in the netns entered: its fd; then the TCP SYNs
 * it saw from src (0: any) to dst:dport (host order), drained: the
 * count, or -1 (a frame dropped among them too).
 */
int	e2e_syn_open(const char *);
int	e2e_syn_count(int, uint32_t, uint32_t, uint16_t);

/* An address, host order, as dotted quad into buf. */
const char	*e2e_ntoa(uint32_t, char *, size_t);

/*
 * The supervisor.  It holds the lock, sets itself the subreaper, and
 * runs fn in a child, whose output it relays to its own and, out not
 * NULL, to that file; whatever way the child ends -- or past its
 * deadline, TERMed then KILLed -- every descendant left gets CONT and
 * TERM, then KILL after grace_ms, any survivor said, and the state file
 * the child appended (e2e_state) is swept and each of its lines judged.
 * A state file there at the start is a run not swept: a refusal, and
 * "how" says how to sweep it.  Its exit status: the child's, or 1 when
 * anything was left.
 */
int	e2e_supervise(const char *, const char *, const char *, const char *,
	    int (*)(void *), void *, int, int);
/* A run's state swept alone, under the lock: 0 clean, 1 left. */
int	e2e_sweep(const char *, const char *);
/* A directory root's alone, 0700, made if need be: 0, or -1. */
int	e2e_private_dir(const char *);
/*
 * One line of the state file: "link NAME", "cgroup PATH", "dir PATH",
 * "uid N", "mounts DIR", "loops DIR".  Written before the thing it
 * names is made.
 */
void	e2e_state(const char *, ...) __attribute__((format(printf, 1, 2)));
/* "mounts DIR" and "loops DIR" for a scratch directory, made absolute. */
void	e2e_state_rig(const char *);
/*
 * A root suite's main under the supervisor, past deadline_s killed and
 * what its state names swept: e2e_watch(name, deadline_s, suite, argc,
 * argv).  Its lock and state in E2E_WATCH_DIR as name.lock and
 * name.state; argv[1] "-s" sweeps a run left alone.  Not root, suite
 * runs bare.  Its exit status.
 */
/*
 * A program run quiet, its output to /dev/null: its exit status, or -1
 * when it could not be run or did not exit.
 */
int	e2e_run(const char *const argv[]);

#define E2E_WATCH_DIR	"/run/scrotwmos-regress"
int	e2e_watch(const char *, int, int (*)(int, char **), int, char **);

/*
 * make volume (mk/volume.mk) for a test that runs as root, as /bin/sh's
 * -c with "sh", the tree, the rootfs, the volume and its size after it.
 */
#define E2E_MAKE_VOLUME	"exec make -s -f \"$1/mk/volume.mk\" volume " \
	"ROOTFS=\"$2\" VOLUME=\"$3\" VOLUME_SIZE=\"$4\" VOLUME_SUDO="

#endif /* REGRESS_E2E_H */
