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
 * net_switch -- the dom0 end of the net VM: a fixed L2 switch.  The
 * design is in doc/open-questions.html
 * #open-netvm.
 *
 * A port is one client link: a connected AF_UNIX SOCK_SEQPACKET socket,
 * one message one untagged Ethernet frame.  The monitor makes the pair,
 * gives the client end to the client's VMM, keeps a copy of the switch
 * end, and names the port with a tag.  The trunk is the net VM: every
 * frame on it carries an 802.1Q tag, and the tag is the port's.  A
 * frame goes port to trunk (the tag inserted after the MACs) or trunk to
 * port (the tag removed), never port to port.  The switch learns no
 * MAC, checks no source address, floods nothing and parses no IP; the
 * net VM routes and filters, keyed on the tag, and it can address any
 * port: it is inside the network's trusted base.
 * It also reads its own posted buffers, so it sees a client frame the
 * switch then drops.  The trunk tag comes only from the port, never
 * from a client: a client frame that is itself VLAN-tagged is dropped,
 * so no client can stack a tag under ours.
 *
 * The trunk is memory, not a descriptor: the caller (the net VM's VMM)
 * hands in an iovec -- a posted rx chain to fill, a tx chain to send,
 * with no virtio_net_hdr -- so a frame moves once, between the socket
 * and guest memory, by the kernel.  No staging buffer.  The tag is 4
 * bytes the iovec leaves as a gap on the way in and skips on the way
 * out; the gap may span segments.  The caller has proved every segment
 * inside guest memory (vq_chain); the switch checks no address.  A chain
 * is at most UIO_MAXIOV - 1 segments: the gap may cut one in two, and
 * recvmsg(2) takes UIO_MAXIOV.
 *
 * Full buffers: port to trunk never drops a good frame -- it waits in
 * its socket until the trunk has a chain and the port has tokens, so the
 * client's own queue fills and its stack slows.  Trunk to port never
 * waits -- a port that cannot take a frame loses it, so one slow client
 * never stalls the net VM or the other clients.  Round robin shares
 * frames; the token bucket shares bytes.  Every port has a bucket.  The
 * clients share the round and the trunk's chains, so a client can time
 * its own queue and learn how busy the others are.
 *
 * No port passes descriptors.  The monitor makes each pair with
 * net_switch_pair, which turns SCM_RIGHTS off (SO_PASSRIGHTS, Linux
 * 6.16) on both ends before either end leaves it, so a sendmsg of a file
 * into either end fails at the sender.  The kernel checks the receiving
 * end's option at send only: a file queued before it was set still
 * arrives, and its last close would run on the switch's thread, for as
 * long as that file takes.  So the switch does not set the option -- it
 * refuses a socket that does not have it off.  The option is the
 * receiver's own: a holder could turn it back on for its end, and only
 * its end, by setsockopt; so could it ask for a sender's credentials or
 * pidfd (SO_PASSCRED, SO_PASSPIDFD) with every frame.  Only the VMM
 * filters, which let no setsockopt through, keep that off on a client's
 * end; the switch's drop of a frame with control data guards its own end
 * alone.  Peer credentials on either end (SO_PEERCRED, SO_PEERPIDFD)
 * name the monitor that made the pair, not the peer: the tag is a port's
 * only identity.  The queue each way is the sender's SO_SNDBUF,
 * net.core.wmem_default (net.core.wmem_max, were setsockopt let
 * through); a connected pair skips net.unix.max_dgram_qlen.
 *
 * Costs: up is one recvmsg a frame, plus at most one EAGAIN a ready
 * port a poll round (and a poll and an ioctl on the rare empty read);
 * down is one sendmsg a frame and never polls; the tag lookup is one
 * index.  The poll set is built again each round, so the kernel adds
 * and removes a wait entry for every live port on every sleep: on
 * aarch64 (make -C regress bench-vnet, pingpong) the
 * trunk's io thread costs 7.7 us a wakeup with one port and 16.8 us
 * with 32, against 7.2 us on a tap -- about 0.3 us a port a wakeup.  A
 * persistent epoll set, which does not grow with the ports, is not
 * used yet.  Every send and receive is
 * MSG_DONTWAIT, not O_NONBLOCK, because the monitor's copy shares the
 * file description.  On Linux a
 * SEQPACKET send to a gone peer is EPIPE and raises no SIGPIPE (POSIX
 * requires one; the VMM ignores SIGPIPE anyway, vmm/main.c).
 *
 * The switch owns the descriptors it is given and closes them on
 * removal.  The monitor's copy of the switch end keeps a link alive
 * across a restart of the net VM's VMM: frames queued in the socket wait
 * for the next switch.  So the monitor gives a port to a new switch only
 * after it has reaped the old one, or the two split the frames.  It keeps
 * no copy of the client end: a client's VMM ends with its session, and a
 * copy would hide that end's EOF from the switch, so the port would never
 * go down.  A pair ends with its session and never passes to another,
 * or the frames queued in it would cross sessions.  A client that shuts
 * its socket down (shutdown(2) acts on the socket, not the descriptor)
 * takes its port down for good.  The down flag lives here, in the net
 * VM's VMM; carrying it to the monitor is the control plane's.  A port
 * that is down stays down until its session ends: the client's VMM
 * takes no second NIC.
 *
 * The switch runs in the process that holds every client's port: a net
 * VM that escaped its VMM would hold them all.  That is the price of
 * the one-copy trunk; the VMM's own uid and namespaces are what bound it.
 *
 * The calls it makes, which a caller's syscall filter must let through:
 * getsockopt (SO_TYPE, SO_PASSRIGHTS, SO_COOKIE -- those optnames only:
 * SO_PEERPIDFD would hand out a pidfd of the root monitor), getpeername,
 * recvmsg (MSG_DONTWAIT on a port; MSG_DONTWAIT | MSG_CMSG_CLOEXEC on
 * the control socket), sendmsg (MSG_DONTWAIT), close, and on an empty
 * read poll and ioctl FIONREAD.  A filter that kills on the last two
 * would let one empty message end the VMM.  net_switch_pair and
 * net_switch_ctl_send are the monitor's, not the VMM's.
 *
 * The control socket, monitor to trunk: one record a SEQPACKET message,
 * the port's descriptor in SCM_RIGHTS on ADD.  The two ends ship in one
 * release, so the record has no version: a record the ends disagree on
 * is a broken release, and the trunk stops.  There is no reply -- the
 * trunk shuts its side for writing -- so a port the switch refuses is
 * known only from the trunk's log; the monitor keeps its own book of
 * tags and slots and sends only what fits.  What the monitor owes (5b,
 * doc/open-questions.html #open-netvm): its end is close-on-exec and
 * held by the monitor alone, or the EOF that stops the trunk never
 * comes; after the trunk's shutdown that end reads EOF for ever, so it
 * is never polled for input and the trunk's death is learned from its
 * pid; SO_PASSRIGHTS is off on it.  Until 5d a tag comes back with its
 * slot, as the net VM never hears it was dropped; from 5d a tag is sent
 * again only after the net VM's agent has dropped it.
 *
 * Not thread-safe: the caller makes every call from one thread, or
 * under one lock.  Time is the caller's CLOCK_MONOTONIC, nanoseconds.
 */

#ifndef _NET_SWITCH_H_
#define _NET_SWITCH_H_

#include <sys/types.h>
#include <sys/socket.h>	/* before the fallbacks: SCM_PIDFD */
#include <sys/uio.h>

#include <linux/if_ether.h>	/* ETH_HLEN, ETH_FRAME_LEN, ETH_ALEN */

#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/libbus/bus_msg.h"		/* BUS_NET_TAG_MIN, _MAX */
#include "lib/libsession/privsep.h"	/* MONITOR_MAX_SESSIONS */

/* Linux 6.16, asm-generic/socket.h; older libc headers lack it. */
#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS	83
#endif
/* Linux 6.5, asm-generic/socket.h: a pidfd of the sender, as SCM_PIDFD. */
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD	76
#endif
#ifndef SCM_PIDFD
#define SCM_PIDFD	0x04
#endif

/*
 * One a session, a tag its slot + 1; and one past them, NET_TAG_BACKUP,
 * the backup VM's when its place is NFS or SMB.
 */
#define NET_SWITCH_PORTS	(MONITOR_MAX_SESSIONS + 1)
#define NET_TAG_BACKUP		NET_SWITCH_PORTS
#define NET_SWITCH_SEGS		(UIO_MAXIOV - 1)	/* a chain's segments */
#define NET_SWITCH_VIDS		4096	/* every 12-bit VLAN ID */
#define NET_SWITCH_MACS		(2 * ETH_ALEN)	/* the tag goes after */
/*
 * The trunk's MAC, the net VM's side of every port: its VMM gives it
 * (vnet_mac_plan), and the net VM's PID 1 knows the trunk by it from its
 * other device, the uplink, whatever the kernel named each.
 */
#define NET_TRUNK_MAC		{ 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 }
#define NET_SWITCH_TAGLEN	4	/* TPID 0x8100, then the TCI */
#define NET_SWITCH_TRUNK_MAX	(ETH_FRAME_LEN + NET_SWITCH_TAGLEN)
#define NET_SWITCH_CHARGE_MIN	64	/* bytes any frame costs, dropped too */
#define NET_SWITCH_RATE_MAX	(1ULL << 32)	/* bytes: a rate, a burst */
/*
 * What the monitor gives every client port (its ADD): a gigabit, and a
 * burst of 16 ms of it -- over the 2 ms of rate port_add asks of one.
 */
#define NET_SWITCH_PORT_RATE	125000000ULL	/* bytes a second */
#define NET_SWITCH_PORT_BURST	2000000ULL	/* bytes */

/* Counters, per port.  "up" is port to trunk, "down" trunk to port. */
struct net_switch_stats {
	uint64_t	up_frames;
	uint64_t	up_bytes;
	uint64_t	up_bad;		/* runt, oversize, tagged, cmsg, lost */
	uint64_t	down_frames;
	uint64_t	down_bytes;
	uint64_t	down_full;	/* the port could not take it now */
	uint64_t	down_err;	/* the port is gone: dropped */
};

struct net_switch_port {
	int			fd;	/* -1: slot free */
	uint64_t		cookie;	/* the socket itself, however dup'd */
	uint16_t		tag;
	int			tap;	/* a container's tap, not a socket */
	int			polled;	/* poll asked for POLLIN since add */
	int			down;	/* the peer is gone: never polled */
	uint64_t		rate;	/* bytes a second */
	uint64_t		burst;	/* bytes */
	int64_t			tokens;	/* below 0: the last frame's debt */
	uint64_t		stamp;	/* ns the tokens are counted to */
	struct net_switch_stats	st;
};

struct net_switch {
	struct net_switch_port	port[NET_SWITCH_PORTS];
	uint8_t			bytag[NET_SWITCH_VIDS];	/* slot + 1 */
	unsigned		next;		/* round-robin cursor */
	uint64_t		trunk_bad;	/* see net_switch_down */
	uint64_t		trunk_unknown;	/* a tag no port has */
};

/*
 * Make a port's pair into sv, the one way net_switch_port_add accepts:
 * AF_UNIX SOCK_SEQPACKET, close-on-exec, blocking (every call the switch
 * makes says MSG_DONTWAIT itself), SCM_RIGHTS off on both ends.
 * sv[0] and sv[1] are alike; the caller gives one to the switch and one
 * to the client, and closes them.  0 on success; -1 with the errno of
 * the socketpair(2) or setsockopt(2) that failed -- ENOPROTOOPT on a
 * kernel before 6.16 -- sv set to -1 and nothing left open.
 */
int	net_switch_pair(int sv[2]);

/*
 * The one pair maker for a socket with an end that must not carry
 * descriptors: an AF_UNIX pair of type (SOCK_SEQPACKET, SOCK_STREAM),
 * close-on-exec both ends, with SO_PASSRIGHTS off (Linux 6.16) on each
 * end flags names -- the kernel checks the receiver's flag, so an end
 * that is off takes none.  NET_RIGHTS_ON, 0, turns none off: both ends
 * take descriptors.  And NET_RIGHTS_SHUT_0 shuts sv[0] for reading: it
 * only sends, and Linux mirrors that to sv[1], whose every send is EPIPE;
 * an end so shut polls readable for ever.  The switch's ports (both),
 * the monitor's sync channel (its end), its async channel (both, its end
 * shut), the trunk's bus (both), a client's bus (the client's end) and
 * the trunk's control socket (the monitor's end, shut).  0, or -1 with
 * errno, both ends -1 and nothing open.
 */
#define NET_RIGHTS_ON		0	/* both ends take descriptors */
#define NET_RIGHTS_OFF_0	1	/* sv[0] takes none */
#define NET_RIGHTS_OFF_1	2	/* sv[1] takes none */
#define NET_RIGHTS_OFF_BOTH	3
#define NET_RIGHTS_SHUT_0	4	/* sv[0] shut for reading */
int	net_rights_pair(int type, int flags, int sv[2]);

/*
 * The one check of an end that must take no descriptor, wherever it came
 * from.  net_sock_rights: fd's SO_PASSRIGHTS, 0 or 1, or -1 when it
 * cannot say (not AF_UNIX, or a kernel before 6.16).  net_sock_ok: fd a
 * connected SOCK_SEQPACKET whose SO_PASSRIGHTS is rights.  The switch's
 * ports, its control socket, the trunk's bus, a 3D VMM's bus and switch
 * port, and the GPU device's -R.
 */
int	net_sock_rights(int fd);
int	net_sock_ok(int fd, int rights);
/*
 * fd's own end made to take no descriptor -- SO_PASSRIGHTS off, the flag
 * the kernel asks of the receiver -- when it is an AF_UNIX socket: 0 when
 * it takes none after, or is none; -1 with errno when the kernel refused
 * the flag, and it still would.  A socket whose flag can be read can be
 * set (net/core/sock.c): only a security module or a filter refuses.
 * The VMM's stdio on a 3D GPU path, the launcher's, which may be a
 * journald stream (doc/design-vmm-gfx.md, decision 1).
 */
int	net_sock_take_none(int fd);

/*
 * Whether the ethertype at off in v -- wherever the segments cut it -- is
 * a VLAN tag's: 802.1Q, 802.1ad or 0x9100.  The switch refuses a client
 * frame so tagged (a stacking attempt), and the net VM's uplink one it
 * sends (an untagged LAN).  1 or 0.
 */
int	net_frame_tagged(const struct iovec *v, int cnt, uint64_t off);

/*
 * A chain's bytes, summed in 64 bits; and the pieces of v that cover
 * [off, off + len) into out, each a byte at least and from a segment of
 * its own, so at most min(cnt, len): their count.  The caller has proved
 * v holds off + len bytes.
 */
uint64_t net_iov_total(const struct iovec *v, int cnt);
int	net_iov_slice(const struct iovec *v, int cnt, uint64_t off,
	    uint64_t len, struct iovec *out);

/*
 * A byte bucket, the switch's ports' and the gfx VM's trunk's
 * (vmm/vgpu_trunk.h): tokens topped up at rate bytes a second to burst,
 * for the time since *stamp, which the refill moves; debt is the most a
 * charge can take it below 0.  net_bucket_wait: the ns from now until a
 * bucket at or below 0 has a token again, never 0.
 */
void	net_bucket_refill(int64_t *tokens, uint64_t *stamp, uint64_t rate,
	    uint64_t burst, uint64_t debt, uint64_t now);
uint64_t net_bucket_wait(int64_t tokens, uint64_t stamp, uint64_t rate,
	    uint64_t now);

/* Every slot free, no tag known. */
void	net_switch_init(struct net_switch *sw);

/*
 * Take fd as the port for tag, its up direction limited to rate bytes a
 * second and burst bytes at once, the bucket full at now.  Counters
 * start at 0.  -1 with errno EINVAL for a tag out of range, a rate or
 * burst of 0 or above RATE_MAX, a burst under two milliseconds of rate
 * (rate / 500: the poll timeout's grain and its overshoot, below which
 * the port could not reach its rate), an fd that is not a connected
 * AF_UNIX SOCK_SEQPACKET socket, or one with SCM_RIGHTS not off (or a
 * kernel before 6.16, which cannot turn it off); EEXIST for a tag in
 * use or a socket already a port (any descriptor of it); ENOSPC when
 * every slot is taken.  On failure the fd stays the caller's.
 */
int	net_switch_port_add(struct net_switch *sw, int fd, uint16_t tag,
	    uint64_t rate, uint64_t burst, uint64_t now);

/*
 * Take fd as the port for tag, as net_switch_port_add does, but a tap:
 * a container's, in its own netns (stage 5).  Proved by fstat alone --
 * a character device 10:200, /dev/net/tun -- as the trunk has no ioctl
 * for it; the monitor proved its flags (IFF_TAP | IFF_NO_PI, no
 * VNET_HDR) and made it non-blocking.  No identity check: every tun fd
 * is the one /dev/net/tun inode, and the monitor makes each tap once and
 * is the only sender; a second port on one tag is refused, as ever.
 * -1 with errno EINVAL for a tag, rate or burst out of range or an fd
 * that is no tun; EEXIST for a tag in use; ENOSPC.
 */
int	net_switch_tap_add(struct net_switch *sw, int fd, uint16_t tag,
	    uint64_t rate, uint64_t burst, uint64_t now);

/* Close and forget the port for tag.  -1 with errno ENOENT if none. */
int	net_switch_port_del(struct net_switch *sw, uint16_t tag);

/* Close every port; the switch is as after init. */
void	net_switch_close(struct net_switch *sw);

#define NET_SWITCH_CTL_ADD	1	/* the port's fd in SCM_RIGHTS */
#define NET_SWITCH_CTL_DEL	2	/* no fd; rate and burst 0 */
/*
 * The uplink's carrier: no fd, tag 0, rate and burst 0.  Not the
 * switch's: net_switch_ctl hands it back.
 */
#define NET_SWITCH_CTL_LINK_DOWN 3
#define NET_SWITCH_CTL_LINK_UP	4
/* A container's tap (stage 5): an ADD, its fd a tap's. */
#define NET_SWITCH_CTL_ADD_TAP	5

/* One control record; host byte order, both ends one release. */
struct net_switch_ctl {
	uint32_t	op;
	uint32_t	tag;		/* checked in 32 bits, then narrowed */
	uint64_t	rate;		/* ADD: bytes a second; else 0 */
	uint64_t	burst;		/* ADD: bytes; else 0 */
};
_Static_assert(sizeof(struct net_switch_ctl) == 24 &&
    offsetof(struct net_switch_ctl, op) == 0 &&
    offsetof(struct net_switch_ctl, tag) == 4 &&
    offsetof(struct net_switch_ctl, rate) == 8 &&
    offsetof(struct net_switch_ctl, burst) == 16,
    "the control record's layout, both ends");

/*
 * Whether ctl can be a trunk's control socket: a connected AF_UNIX
 * SOCK_SEQPACKET socket that takes descriptors (SO_PASSRIGHTS on) and no
 * credentials, pidfd or security label with them (SO_PASSCRED,
 * SO_PASSPIDFD, SO_PASSSEC off).  0 when it can; -1 with errno EINVAL.
 * Checked before the trunk's filter, which lets no setsockopt through,
 * so these stay off.  Another control message (a timestamp, were one
 * on) carries no descriptor, and net_switch_ctl refuses it (EPROTO).
 */
int	net_switch_ctl_ok(int ctl);

/*
 * One fixed record over a connected SOCK_SEQPACKET socket, the one
 * transport the switch's control socket and the monitor's sync channel
 * (mon_sync.h) share.  net_rec_send sends len bytes and fd (or -1 for
 * none) in SCM_RIGHTS, never blocking, all or nothing: 0, or -1 with
 * errno in the classes net_switch_ctl_send names.  net_rec_recv takes
 * one record of exactly len bytes, never blocking, into rec (zeroed
 * first), and in *fd the one descriptor it carried, or -1: 0, or -1 with
 * errno EAGAIN (none waiting), ENOTCONN (the peer closed its end: EOF,
 * told from an empty record by the socket), EPROTO (a length not len,
 * an empty record among them; a truncated control message; a control
 * message other than SCM_RIGHTS; more than one descriptor -- every
 * descriptor it carried is closed, and rec holds what arrived), or
 * recvmsg's.
 */
int	net_rec_send(int s, const void *rec, size_t len, int fd);
int	net_rec_recv(int s, void *rec, size_t len, int *fd);

/*
 * The same with up to two descriptors, the gfx VM's control socket's
 * (vmm/vgpu_trunk.h): fds[0] to fds[nfd - 1] sent; taken into fds, *nfd
 * of them.  A third the kernel closes, and the record, its descriptors
 * closed, is EINVAL; the rest as net_rec_recv's.
 */
int	net_rec_send_fds(int s, const void *rec, size_t len, const int *fds,
	    int nfd);
int	net_rec_recv_fds(int s, void *rec, size_t len, int fds[2], int *nfd);

/*
 * The monitor's sender: one record, and fd (or -1 for none) in
 * SCM_RIGHTS.  Never blocks, and all or nothing: 0 when sent; else -1,
 * nothing sent, and errno in one of three classes:
 *   EAGAIN, ENOBUFS	the trunk is not reading yet: send again when
 *			the end polls POLLOUT (poll it for that alone).
 *   EPIPE, ECONNRESET	the trunk is gone (ECONNRESET: it left records
 *			unread).  No SIGPIPE.
 *   anything else	the caller's bug: a bad fd (EBADF), a trunk end
 *			that takes no descriptor (EPERM), no memory.
 */
int	net_switch_ctl_send(int ctl, const struct net_switch_ctl *rec, int fd);

/*
 * The trunk's receiver: take one record from ctl and apply it -- one a
 * call, so the caller's lock is held for one; poll is level-triggered
 * and brings the next.  0 when a port was added or deleted, or a LINK
 * taken: *link 1 for up, 0 for down; else -1.  -1 with errno:
 *   EAGAIN		none waiting.
 *   EINVAL, EEXIST,
 *   ENOSPC, ENOENT	the switch refused the port (port_add, port_del);
 *			its fd is closed.  *tag names it.  Go on.
 *   EPROTO		the ends disagree: a length not the record's (an
 *			empty record among them), a truncated control
 *			message (a descriptor the kernel could not install,
 *			EMFILE, among them), an unknown op, a tag outside
 *			BUS_NET_TAG_MIN..MAX (a LINK's 0), the wrong
 *			descriptors for the op, rate or burst on DEL or a
 *			LINK, a control message other than SCM_RIGHTS.
 *			Every descriptor it carried is closed.  Stop.
 *   ENOTCONN		the monitor closed its end: EOF, told from an
 *			empty record by the socket (poll, FIONREAD); an
 *			empty record as the last message before the close
 *			counts as the close.  Stop.
 *   anything else	from recvmsg.  Stop.
 * *tag is the record's tag when one was read, else 0.
 */
int	net_switch_ctl(struct net_switch *sw, int ctl, uint64_t now,
	    int *link, uint32_t *tag);

/*
 * Fill pfd with NET_SWITCH_PORTS entries, in slot order.  A live port
 * with tokens asks for POLLIN|POLLRDHUP when up_ready (the trunk has a
 * chain posted); every other slot is fd -1, so poll never wakes for a
 * slot the caller cannot serve.  Returns the poll timeout in ms: -1
 * when no port waits for tokens or !up_ready, else the time until the
 * first starved port has a token again, rounded up, at least 1.  A port
 * added or deleted after this call is not served until the next.
 */
int	net_switch_poll(struct net_switch *sw, struct pollfd *pfd,
	    int up_ready, uint64_t now);

/*
 * Port to trunk.  From the slot after the last one served, round robin,
 * try each slot poll marked, at most once: receive its frame into dst --
 * the MACs, a 4-byte gap, the rest -- and write the tag into the gap.
 * A slot with nothing left, or changed since the poll, has its revents
 * cleared, and the next slot is tried.  So is a slot whose frame was
 * dropped -- a runt (an empty message among them), oversize,
 * VLAN-tagged, or carrying control data -- counted in up_bad; and a port
 * whose peer is gone (EOF: shut down with no bytes left to read,
 * ECONNRESET, any error but EAGAIN and EFAULT), which goes down, counted
 * nowhere else.  Every frame received, dropped or not, costs its port
 * the bytes received, at least CHARGE_MIN, at most ETH_FRAME_LEN.
 * Returns the tagged length; 0 when no slot has a frame; -1 with errno
 * EINVAL, before any receive, for a dst of more than SEGS segments or
 * less than TRUNK_MAX bytes -- the chain is not usable; -1 with errno
 * EFAULT when the kernel could not write dst: that frame is lost,
 * counted in up_bad, and costs nothing -- the caller's fault, not the
 * client's.
 */
ssize_t	net_switch_up(struct net_switch *sw, struct pollfd *pfd,
	    const struct iovec *dst, int dstcnt, uint64_t now);

/*
 * Trunk to port.  src is one frame from the net VM, tagged; its length
 * is the sum of the segments.  The first 16 bytes are copied out once
 * and only the copy is examined; the send takes the MACs from the copy
 * and the rest from src, skipping the tag.  Counted in trunk_bad: more
 * than SEGS segments, a length under ETH_HLEN + TAGLEN or over
 * TRUNK_MAX, a TPID other than 0x8100, a VID of 0 or 4095; PCP and DEI
 * are ignored.  A VID no port has is trunk_unknown.  Otherwise the
 * frame goes to the port, or is dropped and counted on the port:
 * down_err when the port is down, or its peer gone (EPIPE, ECONNRESET),
 * which takes it down; down_full for any other failure (EAGAIN,
 * ENOBUFS), which does not.  Never blocks, never fails: the caller
 * returns the chain.
 */
void	net_switch_down(struct net_switch *sw, const struct iovec *src,
	    int srccnt);

#endif
