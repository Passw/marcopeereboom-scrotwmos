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

#ifndef _BUS_MSG_H_
#define _BUS_MSG_H_

/*
 * bus_msg — wire protocol between compositor and session daemon.
 *
 * All fields are uint64_t, native endian (negotiated at handshake).
 * No strings.  Large payloads (pixel buffers) are
 * referenced out-of-band via offset+length, never serialized inline.
 *
 * The first field of every message is the type.  A type the receiver
 * does not know fails the receive, and the connection ends.  So a new
 * type is a new BUS_VERSION_MINOR, and a sender sends it only to a peer
 * whose minor is at least the one that brought it.  A minor can also
 * bring no type, only a promise of what the peer does with one, or a
 * type's new size, which the sender then requires of its peer
 * (BUS_MINOR_NET_REACH).
 */

#include <sys/param.h>	/* howmany, NBBY, isset */

#include <stddef.h>
#include <stdint.h>

/* Protocol version.  Bump major on breaking changes. */
#define BUS_VERSION_MAJOR	3
#define BUS_VERSION_MINOR	23	/* 1: NET_PORT_ADD, _DEL; 2:
					 * NET_PORT_DROPPED, every DEL
					 * answered; 3: NET_TIME; 4:
					 * CLIP_SYNC; 5: BUF_*; 6: frames
					 * as BUF_*; 7: BUF_PICK,
					 * BUF_GIVE; 8: NET_PORT_ADD's
					 * reach; 9: the scene; 10:
					 * NET_WIFI_*, NET_UPLINK; 11:
					 * NET_UPLINK_MODE, NET_UPLINK's
					 * standby lease; 12: NET_STATS;
					 * 13: NET_STATS's NICs;
					 * 14: MENU, POINTER on surface 0;
					 * 15: DEV_USB, DEV_GONE, DEV_AUTH,
					 * DEV_INPUT; 16: SPAWN_JOB,
					 * _ARG, _IN, _STOP, _OUT, _EXIT,
					 * _IN_TAKEN, _OUT_TAKEN; 17:
					 * NET_STATS for 257 ports; 18:
					 * SPAWN_DONE; 19: OPEN, _DATA,
					 * _TAKEN, _DONE, _HERE, _OWN,
					 * FILE_IN, _TAKEN, _FAILED; 20:
					 * SPAWN_OWN; 21:
					 * NET_STATS a port more,
					 * dev.vm's; 22: DEV_LINK,
					 * NET_DEVVM_LINK; 23:
					 * NET_UPLINK_MODE's devvm */
/* The minor the net VM's Wi-Fi types need, both ways (see below). */
#define BUS_MINOR_NET_WIFI	10
/* The minor NET_UPLINK needs from the compositor (see below). */
#define BUS_MINOR_NET_UPLINK	10
/*
 * The minor NET_UPLINK_MODE needs from the net VM, its size with devvm
 * (see below): the relay takes no net VM below it.
 */
#define BUS_MINOR_NET_MODE	23
/*
 * The minor NET_STATS needs from the compositor, and its size, a count
 * for each of its ports, dev.vm's too, from the net VM (see below).
 */
#define BUS_MINOR_NET_STATS	21
/* The minor DEV_LINK needs of the compositor, NET_DEVVM_LINK of the net VM. */
#define BUS_MINOR_DEV_LINK	22
/*
 * The minor of a session's menus: it says when one opens and closes
 * (MENU), and takes a POINTER press on surface 0 as a press outside
 * its windows, which closes it.  dom0 sends that only to a session of
 * this minor or more: below it, scrotwmd took any POINTER as one on the
 * window with the keys.
 */
#define BUS_MINOR_MENU		14
/* The minor the net VM's port types need, both ways (see below). */
#define BUS_MINOR_NET_PORT	2
/*
 * The minor whose NET_PORT_ADD carries the port's reach: the relay takes
 * no net VM below it, as an ADD of 8 is longer than one of 2.  The net
 * VM and the compositor are one release; no session takes an ADD.
 */
#define BUS_MINOR_NET_REACH	8
/* The minor NET_TIME needs from the net VM (see below). */
#define BUS_MINOR_NET_TIME	3
/* The minor CLIP_SYNC needs from a session (see below). */
#define BUS_MINOR_CLIP_SYNC	4
/* The minor the GPU buffer messages need, both ways (see below). */
#define BUS_MINOR_GPU_BUF	5
/*
 * The minor of a session that takes BUF_FORMATS and sends its frames as
 * BUF_*: it brings no type.  dom0 offers modifiers (n > 0) only to it;
 * to a session of minor 5 BUF_FORMATS has n 0, and it copies.
 */
#define BUS_MINOR_GPU_FRAME	6
/*
 * The minor of dom0 buffers: a session of it picks a modifier (BUF_PICK)
 * and renders into the buffers dom0 gives it (BUF_GIVE), never its own.
 */
#define BUS_MINOR_GPU_GIVE	7
/*
 * The minor of the scene: dom0 sends the screen what to draw
 * (SCREEN_OUTPUT, SRC_ADD, SRC_DROP, SCENE_ITEMS, SCENE).  Only to
 * the screen, never to a session.
 */
#define BUS_MINOR_SCENE		9
/* The minor dev.vm's USB types need, both ways (see below). */
#define BUS_MINOR_DEV		15
/*
 * The minor of a spawn's job (scrotwmctl(1)): SPAWN_JOB and the
 * messages of its job, both ways.  The keyboard's SPAWN goes to any
 * session.
 */
#define BUS_MINOR_SPAWN_JOB	16
/*
 * The minor of SPAWN_DONE: a session sends one for each SPAWN, and only
 * to a compositor of it or more.
 */
#define BUS_MINOR_SPAWN_DONE	18

/*
 * The minor of a file opened in a disposable (OPEN and FILE_IN, below):
 * a session below it sends no OPEN, and no shape below it is given a
 * file.
 */
#define BUS_MINOR_OPEN		19
/* The minor of a job a session runs itself (SPAWN_OWN, below). */
#define BUS_MINOR_SPAWN_OWN	20

/* --- Message types ------------------------------------------------------- */

/* Control */
#define BUS_MSG_HELLO		0x0001	/* handshake: version + endian */
#define BUS_MSG_HELLO_ACK	0x0002	/* handshake response */
#define BUS_MSG_PING		0x0003
#define BUS_MSG_PONG		0x0004
#define BUS_MSG_SHUTDOWN	0x0005	/* compositor tells session to die */

/* Surface channel — session → compositor */
#define BUS_MSG_SURFACE_CREATE	0x0100
#define BUS_MSG_SURFACE_DAMAGE	0x0101
#define BUS_MSG_SURFACE_RESIZE	0x0102
#define BUS_MSG_SURFACE_DESTROY	0x0103

/* Surface configure — compositor → session (tiling geometry) */
#define BUS_MSG_SURFACE_CONFIGURE 0x0104

/* Surface close — compositor → session (request client close) */
#define BUS_MSG_SURFACE_CLOSE	0x0105

/* Frame damage — session → compositor (full composited output) */
#define BUS_MSG_FRAME_DAMAGE	0x0106

/* Session tells compositor the surface's title/app_id changed. */
#define BUS_MSG_SURFACE_META	0x0107

/* Session forwards a client state request (F11 fullscreen etc.). */
#define BUS_MSG_SURFACE_REQUEST	0x0108

/*
 * Compositor tells the session its output size.  Sent at session
 * launch and whenever the compositor's output layout changes, so the
 * session's headless output always advertises the real screen size —
 * clients like Firefox cache wl_output metrics at connect time and
 * lay out for whatever screen they first saw.
 */
#define BUS_MSG_OUTPUT_SIZE	0x0109

/* Session tells compositor a menu of it opened or closed (minor 14). */
#define BUS_MSG_MENU		0x010a

/* Input channel — compositor → session */
#define BUS_MSG_KEY		0x0200
#define BUS_MSG_POINTER		0x0201
#define BUS_MSG_ENTER		0x0202
#define BUS_MSG_LEAVE		0x0203
#define BUS_MSG_SCROLL		0x0204

/*
 * Compositor ships its active xkb keymap to the session so the
 * session's virtual keyboard resolves the forwarded keycodes with the
 * same map the host used.  Without this, any host keymap that differs
 * from the session's built-in default (virtual keyboards, non-us
 * layouts) delivers wrong keysyms to session clients.
 *
 * The keymap text is the message payload (wayland-style: the bytes
 * include the terminating NUL), carried in-band and not as a
 * descriptor: a container's socketpair could pass an fd, but a VM's
 * bus is virtio-console, a plain byte stream that drops whatever rides
 * beside the bytes.  In-band, the same message reaches both.
 */
#define BUS_MSG_KEYMAP		0x0205

/*
 * The clipboard never leaves its session: each session's compositor
 * holds its own, and no clipboard data rides the bus.  CLIP_SYNC goes
 * compositor to session, to a peer at minor 4 or more: whether the
 * session's PRIMARY and CLIPBOARD are one (wayland_clipboard_sync).
 */
#define BUS_MSG_CLIP_SYNC	0x0304	/* PRIMARY and CLIPBOARD one, or not */

/* Shared memory — session → compositor */
#define BUS_MSG_SHM_CREATE	0x0400	/* create region, fd via SCM_RIGHTS */
#define BUS_MSG_SHM_DESTROY	0x0401	/* unmap region */

/*
 * GPU buffers, between dom0 and a container session at minor 5 or more:
 * the session's composited frames as dma-bufs dom0 shows in place.
 * BUF_FORMATS (to the session) opens an epoch: its size and the
 * modifiers dom0 can import, n 0 for none (the session copies).  BUF_ADD
 * (to dom0, the dma-buf's fd beside it) gives a buffer of that epoch a
 * serial; BUF_FRAME names the serial of a finished frame and its damage;
 * BUF_REMOVE takes a serial back; and BUF_RELEASE (to the session) hands
 * back the serials dom0 no longer shows.  At minor 7 dom0 makes the
 * buffers: BUF_PICK (to dom0) names the one modifier of the epoch the
 * session renders, and BUF_GIVE (to the session, the dma-buf's fd beside
 * it, BUF_ADD's payload) gives it each buffer of the epoch and its
 * serial; the session sends no BUF_ADD.  Fixed sizes, every field
 * bounded: the validators below.
 */
#define BUS_MSG_BUF_FORMATS	0x0410	/* dom0 -> session */
#define BUS_MSG_BUF_ADD		0x0411	/* session -> dom0, a dma-buf fd */
#define BUS_MSG_BUF_FRAME	0x0412	/* session -> dom0 */
#define BUS_MSG_BUF_REMOVE	0x0413	/* session -> dom0 */
#define BUS_MSG_BUF_RELEASE	0x0414	/* dom0 -> session */
#define BUS_MSG_BUF_PICK	0x0415	/* session -> dom0 */
#define BUS_MSG_BUF_GIVE	0x0416	/* dom0 -> session, a dma-buf fd */

/*
 * The scene, between dom0 and the screen, which composites every
 * output's frame: SCREEN_OUTPUT opens an output's epoch, as BUF_FORMATS
 * a session's (its size and the modifiers dom0 shows; epochs are unique
 * across outputs, so a BUF_ADD's epoch names its output); SRC_ADD gives
 * the screen a source to draw by id, its dma-buf or a read-only memfd
 * beside it; SRC_DROP takes it back; a frame is SCENE_ITEMS, up to
 * BUS_SCENE_CHUNK items each, in order, then SCENE, its count and its
 * damage.  The screen answers with BUF_ADD and BUF_FRAME, as a session.
 * Fixed sizes, every field bounded: the validators below.
 */
#define BUS_MSG_SCREEN_OUTPUT	0x0700	/* dom0 -> screen */
#define BUS_MSG_SRC_ADD		0x0701	/* dom0 -> screen, a dma-buf or memfd */
#define BUS_MSG_SRC_DROP	0x0702	/* dom0 -> screen */
#define BUS_MSG_SCENE_ITEMS	0x0703	/* dom0 -> screen */
#define BUS_MSG_SCENE		0x0704	/* dom0 -> screen */

/*
 * Process control.  SPAWN launches the keyboard's program in the
 * session, answered with nothing.  SPAWN_JOB starts a job (scrotwmctl(1)):
 * its words follow in SPAWN_ARG, len bytes in all, and it runs when the
 * last one comes.  SPAWN_IN carries its stdin, n 0 closing it; the
 * session answers SPAWN_IN_TAKEN as it writes stdin to the job.  The
 * session sends the job's stdout and stderr in SPAWN_OUT, and
 * SPAWN_OUT_TAKEN answers what the compositor passed on.  Neither side
 * sends more than BUS_SPAWN_WINDOW of a job's stdin or output that the
 * other has not taken: a job that is not read waits, and nothing is
 * dropped or capped.  One SPAWN_EXIT ends the job, after its output,
 * once the program is reaped and its pipes are closed.  SPAWN_STOP
 * signals the job's process group, TERM, KILL the second time.  A
 * session that cannot track one more job refuses it at once
 * (SPAWN_EXIT, BUS_SPAWN_REFUSED), never runs it with its output lost.
 * The compositor drops a session that names an id it did not give it,
 * or sends past the window.
 */
#define BUS_MSG_SPAWN		0x0500	/* compositor -> session */
#define BUS_MSG_SPAWN_IN	0x0501	/* compositor -> session */
#define BUS_MSG_SPAWN_STOP	0x0502	/* compositor -> session */
#define BUS_MSG_SPAWN_OUT	0x0503	/* session -> compositor */
#define BUS_MSG_SPAWN_EXIT	0x0504	/* session -> compositor */
#define BUS_MSG_SPAWN_JOB	0x0505	/* compositor -> session */
#define BUS_MSG_SPAWN_ARG	0x0506	/* compositor -> session */
#define BUS_MSG_SPAWN_IN_TAKEN	0x0507	/* session -> compositor */
#define BUS_MSG_SPAWN_OUT_TAKEN	0x0508	/* compositor -> session */
#define BUS_MSG_SPAWN_DONE	0x0509	/* session -> compositor */

/*
 * A file a session opens in a disposable (scrotwmos.conf(5), viewer).
 * OPEN asks for it: the session's own id, the file's length and its type,
 * the session's claim, which the compositor matches to a viewer line and
 * never reads more of.  OPEN_DATA carries the bytes, n 0 after the last;
 * OPEN_TAKEN answers what the disposable took, so no more than
 * BUS_SPAWN_WINDOW is out at once; OPEN_DONE ends it, BUS_SPAWN_REFUSED
 * when it was refused or lost, with BUS_OPEN_NO_VIEWER when no viewer
 * line names its type: the session opens that one itself.  OPEN_HERE,
 * the real keyboard's alone, asks the session to open its last file in
 * the session after all.  FILE_IN gives the disposable the bytes, n 0
 * after the last, and FILE_TAKEN answers what it wrote, at
 * BUS_OPEN_PATH; its program then runs with -- and that path as its last
 * words; FILE_FAILED says it could not be written, and the program never
 * runs.  The file's name goes nowhere.  One OPEN at a time for each
 * session, one FILE_IN for each disposable.  OPEN_OWN names a type the
 * session's user gave a handler of their own, which comes before the
 * session's (scrotwmd -o): said, never a fence.
 */
#define BUS_MSG_OPEN		0x050a	/* session -> compositor */
#define BUS_MSG_OPEN_DATA	0x050b	/* session -> compositor */
#define BUS_MSG_OPEN_TAKEN	0x050c	/* compositor -> session */
#define BUS_MSG_OPEN_DONE	0x050d	/* compositor -> session */
#define BUS_MSG_FILE_IN		0x050e	/* compositor -> session */
#define BUS_MSG_FILE_TAKEN	0x050f	/* session -> compositor */
#define BUS_MSG_FILE_FAILED	0x0510	/* session -> compositor */
#define BUS_MSG_OPEN_HERE	0x0511	/* compositor -> session */
#define BUS_MSG_OPEN_OWN	0x0512	/* session -> compositor */

/*
 * SPAWN_OWN -- job id is the session's own, no program: what it does is
 * what, and the rest is a job's, SPAWN_OUT and SPAWN_OUT_TAKEN, SPAWN_IN
 * and SPAWN_IN_TAKEN, SPAWN_STOP and SPAWN_EXIT.  The real keyboard's
 * save and copy out of a disposable into its owner (scrotwmos.conf(5),
 * save_out, copy_out) are two: one job of the disposable's, its output
 * the bytes, and one of the owner's, its stdin the same.
 */
#define BUS_MSG_SPAWN_OWN	0x0513	/* compositor -> session */

/*
 * The control socket (bin/swm-wl/wl_ctl.c, scrotwmctl(1)): a program of
 * the compositor's own uid asks it, never a session.  These go on no bus,
 * and no bus message goes on it but the handshake and PING.  SESSIONS is
 * answered by a CTL_SESSION per session, then CTL_DONE.  SPAWN takes the
 * words its CTL_ARGs sent before it; it is answered by CTL_JOB, then the
 * job's CTL_OUT and one CTL_EXIT, or by CTL_DONE when refused.  STOP is
 * answered by CTL_DONE.  CTL_IN is a job's stdin, as SPAWN_IN; the
 * compositor reads no more of a client while one of its jobs holds
 * BUS_SPAWN_WINDOW of stdin, and sends it no faster than it reads.  A client
 * the user has not approved gets an answer to WAITS, APPROVE and REFUSE
 * alone: WAITS by a CTL_WAIT per client that waits, then CTL_DONE;
 * APPROVE and REFUSE, of a client that waits, by CTL_DONE.
 */
#define BUS_MSG_CTL_SESSIONS	0x0900	/* client -> compositor */
#define BUS_MSG_CTL_SESSION	0x0901	/* compositor -> client */
#define BUS_MSG_CTL_SPAWN	0x0902	/* client -> compositor */
#define BUS_MSG_CTL_IN		0x0903	/* client -> compositor */
#define BUS_MSG_CTL_STOP	0x0904	/* client -> compositor */
#define BUS_MSG_CTL_JOB		0x0905	/* compositor -> client */
#define BUS_MSG_CTL_OUT		0x0906	/* compositor -> client */
#define BUS_MSG_CTL_EXIT	0x0907	/* compositor -> client */
#define BUS_MSG_CTL_DONE	0x0908	/* compositor -> client */
#define BUS_MSG_CTL_WAITS	0x0909	/* client -> compositor */
#define BUS_MSG_CTL_WAIT	0x090a	/* compositor -> client */
#define BUS_MSG_CTL_APPROVE	0x090b	/* client -> compositor */
#define BUS_MSG_CTL_REFUSE	0x090c	/* client -> compositor */
#define BUS_MSG_CTL_ARG		0x090d	/* client -> compositor */
#define BUS_MSG_CTL_READ	0x090e	/* client -> compositor */

/*
 * The net VM's ports -- between the compositor and the net VM's agent
 * alone, and only with a peer at minor 8 or more.  The net VM routes for its
 * clients; each client is a switch port the net VM sees as an 802.1Q VLAN,
 * named by the port's tag.  ADD and DEL give the net VM's router a port as it
 * comes and goes; DROPPED answers a DEL.  The monitor plans the port -- the
 * tag is its session slot + 1, the address net_tap_plan(tag)'s, a function of
 * the tag alone, so the address is a check the receiver makes (addr ==
 * plan(tag)) -- and the compositor relays the plan as it is, composing
 * none.  The port's rate is the switch's, in dom0, and never crosses.
 * "Holds" below means "was ADDed and not yet DELed".
 *
 * The receiver, the net VM's agent: an ADD whose tag is past the ports,
 * or one it holds (the sender sends DEL first, so a lost DEL shows), or
 * whose address is not its tag's plan, or whose reach is none of the
 * three, is refused and logged, with no reply.  An address the uplink's
 * lease meets is taken as any other.
 * Every valid DEL -- a tag within the switch's ports -- held or not, is
 * answered with one DROPPED once no state keyed on the tag or its /30
 * remains -- its device, address, routes, neighbours, conntrack and NAT --
 * so a slot or an address that comes back inherits no one's flows, and a
 * replay to a fresh net VM, which holds nothing, is only ADDs.  It keeps
 * IPv6 off on each port's VLAN until a record carries IPv6, a type of its
 * own.  Every other session's agent, and the compositor from every other
 * session, ends the connection on these types.
 */
#define BUS_MSG_NET_PORT_ADD	0x0600	/* a port: tag, address, reach */
#define BUS_MSG_NET_PORT_DEL	0x0601	/* the port is gone: forget its tag */
#define BUS_MSG_NET_PORT_DROPPED 0x0602	/* session -> compositor: forgotten */

/*
 * The net VM's time: d, the net VM's clock minus dom0's, read on its
 * /dev/ptp_kvm while its ntpd is synced -- an OFFSET for dom0's PLL, or the
 * one STEP of a boot.  The net VM's agent alone sends it, at minor 3 or more;
 * the compositor relays it to the monitor, which judges it (net_time.h).
 * Every other session that sends one loses its bus.
 */
#define BUS_MSG_NET_TIME	0x0603	/* net VM -> compositor: d */

/*
 * The net VM's Wi-Fi: its agent alone sends SCAN, the networks a scan found,
 * and LINK, its link's state; the compositor alone sends it JOIN, the one
 * network the dom0 chose from the world's list, with its key, or none.  At
 * minor BUS_MINOR_NET_WIFI or more, both ways.  Each is fixed and padded, and
 * none is ever logged past its type: an SSID, a scan and a key each say
 * where a person is.
 */
#define BUS_MSG_NET_WIFI_SCAN	0x0604	/* net VM -> compositor */
#define BUS_MSG_NET_WIFI_LINK	0x0605	/* net VM -> compositor */
#define BUS_MSG_NET_WIFI_JOIN	0x0606	/* compositor -> net VM */

/*
 * The net VM's uplink, wired or Wi-Fi: whether it holds a lease, sent by
 * its agent alone at each change, at minor BUS_MINOR_NET_UPLINK or more;
 * the compositor relays it to the monitor, whose network place waits on
 * it.
 */
#define BUS_MSG_NET_UPLINK	0x0607	/* net VM -> compositor */

/*
 * The uplink's mode, F5's (the world's settings): the compositor alone
 * sends it to the net VM at its handshake and at each change, at minor
 * BUS_MINOR_NET_MODE or more.
 */
#define BUS_MSG_NET_UPLINK_MODE	0x0608	/* compositor -> net VM */

/*
 * The net VM's counters, F5's network top: its agent alone sends them,
 * once a second, at minor BUS_MINOR_NET_STATS or more; the compositor
 * keeps the last two and makes the rates.  Never relayed to the monitor.
 */
#define BUS_MSG_NET_STATS	0x0609	/* net VM -> compositor */

/*
 * dev.vm's USB devices: its PID 1 alone sends USB, a device present and its
 * state, for each one at the handshake, at its arrival and after each AUTH,
 * and GONE, one removed; the compositor alone sends it AUTH, a device's
 * authorization on or off, as the dom0's policy says.  At minor
 * BUS_MINOR_DEV or more, both ways.  dev.vm decides nothing: a device binds
 * no driver until an AUTH turns it on.  Every other session that sends one
 * loses its bus.
 */
#define BUS_MSG_DEV_USB		0x0800	/* dev.vm -> compositor */
#define BUS_MSG_DEV_GONE	0x0801	/* dev.vm -> compositor */
#define BUS_MSG_DEV_AUTH	0x0802	/* compositor -> dev.vm */
/*
 * And INPUT, dev.vm's PID 1 alone: the events its USB input devices
 * read, keys, buttons, motion and wheels, which the compositor takes as
 * one keyboard and one pointer of a program's (KEY_PROGRAM).
 */
#define BUS_MSG_DEV_INPUT	0x0803	/* dev.vm -> compositor */
/*
 * And LINK, dev.vm's PID 1 alone: its USB network adapter's carrier, MAC
 * and speed, at each change; the compositor passes it on to the net VM
 * as NET_DEVVM_LINK, at a bounded rate.  At minor BUS_MINOR_DEV_LINK or
 * more.
 */
#define BUS_MSG_DEV_LINK	0x0804	/* dev.vm -> compositor */
#define BUS_MSG_NET_DEVVM_LINK	0x060a	/* compositor -> net VM */

/* --- Pixel formats ------------------------------------------------------- */

#define BUS_FMT_ARGB8888	1
#define BUS_FMT_XRGB8888	2

/* --- Surface create flags ------------------------------------------------ */

/*
 * A layer surface carries the zwlr_layer_shell_v1 layer its client
 * asked for, in the two bits above the flag.  The layer is what the
 * surface is, not a hint: the compositor parents it into the same
 * scene tree a native layer surface of that layer would get, so a
 * flag on its own would leave it guessing — which is how a menu ended
 * up under the bar and a panel above a fullscreen window.  The four
 * values are the protocol's own, BACKGROUND through OVERLAY; the
 * compositor asserts that against the wlr header, where both are in
 * scope.
 */
#define BUS_CREATE_LAYER	(1ULL << 0)	/* a zwlr_layer_shell_v1 surface */
#define BUS_CREATE_LAYER_SHIFT	1
#define BUS_CREATE_LAYER_MASK	(3ULL << BUS_CREATE_LAYER_SHIFT)
#define BUS_CREATE_LAYER_OF(f)	\
	((unsigned)(((f) & BUS_CREATE_LAYER_MASK) >> BUS_CREATE_LAYER_SHIFT))
#define BUS_CREATE_LAYER_SET(l)	\
	(BUS_CREATE_LAYER | ((((uint64_t)(l)) << BUS_CREATE_LAYER_SHIFT) & \
	BUS_CREATE_LAYER_MASK))

/*
 * How the surface takes keyboard input, which is the client's own
 * answer and not the compositor's guess.  The three values are
 * zwlr_layer_surface_v1's own: NONE never takes the keyboard,
 * EXCLUSIVE takes it on map, ON_DEMAND takes it when clicked.  An xdg
 * toplevel has no such refusal to make and always says EXCLUSIVE.
 *
 * NONE lands in swm_win.accepts_focus as false -- the field that
 * already carries exactly this for X11 (ICCCM WM_HINTS.input) and for
 * XWayland -- and libswm's win_noinput() reads it, so every path into
 * focus answers the same way.  A boolean was not enough: it made
 * ON_DEMAND behave as EXCLUSIVE, and a guest panel would steal the
 * seat on map where the identical native one waits to be clicked.
 */
#define BUS_CREATE_KBD_SHIFT	3
#define BUS_CREATE_KBD_MASK	(3ULL << BUS_CREATE_KBD_SHIFT)
#define BUS_CREATE_KBD_NONE	0
#define BUS_CREATE_KBD_EXCLUSIVE 1
#define BUS_CREATE_KBD_ONDEMAND	2
#define BUS_CREATE_KBD_OF(f)	\
	((unsigned)(((f) & BUS_CREATE_KBD_MASK) >> BUS_CREATE_KBD_SHIFT))
#define BUS_CREATE_KBD_SET(k)	\
	((((uint64_t)(k)) << BUS_CREATE_KBD_SHIFT) & BUS_CREATE_KBD_MASK)

/* --- Key/pointer state --------------------------------------------------- */

#define BUS_KEY_PRESSED		1
#define BUS_KEY_RELEASED	0
#define BUS_BTN_PRESSED		1
#define BUS_BTN_RELEASED	0

/* --- Endian magic -------------------------------------------------------- */

#define BUS_ENDIAN_MAGIC	0x0102030405060708ULL

/* --- Message header ------------------------------------------------------ */

/*
 * Every message starts with this header.  Fixed size.
 * Total message size is sizeof(bus_hdr) + hdr.len bytes of payload,
 * where payload is an array of uint64_t fields specific to the type.
 */
struct bus_hdr {
	uint64_t	type;		/* BUS_MSG_* */
	uint64_t	len;		/* payload length in bytes */
	uint64_t	seq;		/* monotonic sequence number */
};

/* --- Message payloads ---------------------------------------------------- */

/*
 * Payloads are flat arrays of uint64_t.  Each struct below defines
 * the payload layout for one message type.  All sizes are in bytes.
 */

/* BUS_MSG_HELLO: initiator → responder */
struct bus_hello {
	uint64_t	endian;		/* BUS_ENDIAN_MAGIC */
	uint64_t	version_major;
	uint64_t	version_minor;
};

/* BUS_MSG_HELLO_ACK: responder → initiator */
struct bus_hello_ack {
	uint64_t	endian;		/* BUS_ENDIAN_MAGIC */
	uint64_t	version_major;
	uint64_t	version_minor;
	uint64_t	status;		/* 0 = ok, nonzero = error */
};

/* BUS_MSG_SURFACE_CREATE */
struct bus_surface_create {
	uint64_t	surface_id;
	uint64_t	width;
	uint64_t	height;
	uint64_t	format;		/* BUS_FMT_* */
	uint64_t	flags;		/* BUS_CREATE_* */
	uint64_t	ws_hint;	/* 0 = none, else workspace idx + 1 */
	uint64_t	parent_id;	/* transient parent, 0 = none */
};

/* BUS_MSG_SURFACE_DAMAGE */
struct bus_surface_damage {
	uint64_t	surface_id;
	uint64_t	x;
	uint64_t	y;
	uint64_t	w;
	uint64_t	h;
	uint64_t	buf_offset;	/* offset into shared region */
	uint64_t	buf_len;	/* size in bytes */
};

/* BUS_MSG_SURFACE_RESIZE */
struct bus_surface_resize {
	uint64_t	surface_id;
	uint64_t	width;
	uint64_t	height;
};

/*
 * BUS_MSG_SURFACE_META — title and app_id, NUL-terminated and
 * truncated to fit.  Sent on map and whenever either changes; both
 * fields always carry the current values.  The compositor uses them
 * for the bar, window search, and quirk matching.
 */
#define BUS_META_TITLE_MAX	192
#define BUS_META_APP_ID_MAX	64

struct bus_surface_meta {
	uint64_t	surface_id;
	char		title[BUS_META_TITLE_MAX];
	char		app_id[BUS_META_APP_ID_MAX];
};

/*
 * BUS_MSG_SURFACE_REQUEST — a session client asked its compositor
 * for a state change; the request is forwarded verbatim and the
 * compositor decides (it may ignore it).
 */
#define BUS_REQ_FULLSCREEN	0
#define BUS_REQ_MAXIMIZE	1
#define BUS_REQ_MINIMIZE	2

struct bus_surface_request {
	uint64_t	surface_id;
	uint64_t	request;	/* BUS_REQ_* */
	uint64_t	value;		/* 0 = unset, 1 = set */
};

/* BUS_MSG_SURFACE_CONFIGURE — compositor tells session the tiled size + state */
#define BUS_STATE_FULLSCREEN	0x01
#define BUS_STATE_MAXIMIZED	0x02
#define BUS_STATE_ACTIVATED	0x04
#define BUS_STATE_HIDDEN	0x08	/* surface on invisible workspace */
#define BUS_STATE_TILED		0x10	/* tiled: honour the size, all edges */

struct bus_surface_configure {
	uint64_t	surface_id;
	uint64_t	x;		/* tiled position within output */
	uint64_t	y;
	uint64_t	width;
	uint64_t	height;
	uint64_t	states;		/* BUS_STATE_* bitmask */
};

/* BUS_MSG_SURFACE_DESTROY */
struct bus_surface_destroy {
	uint64_t	surface_id;
};

/* BUS_MSG_SURFACE_CLOSE */
struct bus_surface_close {
	uint64_t	surface_id;
};

/*
 * BUS_MSG_FRAME_DAMAGE — full composited output frame, at buf_offset in
 * the shared region: 0, or one frame's bytes on, when the session
 * alternates two frames there so that it never writes the one it last
 * named.
 */
struct bus_frame_damage {
	uint64_t	buf_offset;	/* offset into shared region */
	uint64_t	width;
	uint64_t	height;
	uint64_t	stride;		/* bytes per row */
};

/* BUS_MSG_OUTPUT_SIZE — compositor output size for the session */
struct bus_output_size {
	uint64_t	width;
	uint64_t	height;
};

/* BUS_MSG_KEY */
struct bus_key {
	uint64_t	surface_id;
	uint64_t	keycode;
	uint64_t	state;		/* BUS_KEY_PRESSED/RELEASED */
	uint64_t	mods;		/* modifier mask */
};

/*
 * BUS_MSG_POINTER.  surface_id 0 is none of the session's windows: a
 * press there is a press outside them all, and closes a menu the
 * session has open.  dom0 sends it only at BUS_MINOR_MENU or more, to
 * the session the user gave the last press or key, if its MENU said
 * open, once for each MENU open; with button BTN_LEFT, x and y 0: no
 * more of a press elsewhere than that there was one.
 */
struct bus_pointer {
	uint64_t	surface_id;
	uint64_t	x;
	uint64_t	y;
	uint64_t	button;
	uint64_t	state;		/* BUS_BTN_PRESSED/RELEASED */
};

/* BUS_MSG_MENU: open 1, a menu (a popup with a grab) opened; 0, closed. */
struct bus_menu {
	uint64_t	open;
};

/* BUS_MSG_ENTER / BUS_MSG_LEAVE */
struct bus_enter_leave {
	uint64_t	surface_id;
};

/* BUS_MSG_SCROLL — scroll/axis events from compositor to session */
struct bus_scroll {
	uint64_t	surface_id;
	uint64_t	orientation;	/* WL_POINTER_AXIS_* (0=vertical, 1=horiz) */
	uint64_t	source;		/* WL_POINTER_AXIS_SOURCE_* */
	uint64_t	delta;		/* double × 256, stored as two's complement */
	uint64_t	delta_discrete;	/* int32_t as uint64_t two's complement */
};

/*
 * BUS_MSG_KEYMAP — the keymap text is the message payload; hdr.len is
 * its length in bytes (size includes the terminating NUL, wayland-
 * style).  The payload is variable and large — a real keymap is tens
 * of kilobytes — so it does not ride in the bus_msg union like the
 * fixed payloads do: bus_conn carries it out-of-line into a heap
 * buffer bounded by BUS_KEYMAP_MAX.  This struct is the length the
 * sender validates before it puts the bytes on the wire.
 */
#define BUS_KEYMAP_MAX	(1024 * 1024)
struct bus_keymap {
	uint64_t	size;
};

/* BUS_MSG_CLIP_SYNC */
struct bus_clip_sync {
	uint64_t	on;		/* 0 or 1 */
};

/* BUS_MSG_SHM_CREATE — session sends memfd to compositor via SCM_RIGHTS */
struct bus_shm_create {
	uint64_t	shm_id;		/* unique region identifier */
	uint64_t	size;		/* region size in bytes */
};

/* BUS_MSG_SHM_DESTROY — session tells compositor to unmap */
struct bus_shm_destroy {
	uint64_t	shm_id;
};

#define BUS_BUF_MODIFIERS	16	/* modifiers in a BUF_FORMATS */
#define BUS_BUF_PLANES		4	/* planes in one buffer, one fd */
#define BUS_BUF_DAMAGE		16	/* rects in a BUF_FRAME */
#define BUS_BUF_LIVE		4	/* buffers a session holds at once */
#define BUS_BUF_XRGB8888	0x34325258	/* DRM_FORMAT_XRGB8888 */

/* BUS_MSG_BUF_FORMATS: an epoch, its size, dom0's render node, modifiers */
struct bus_buf_formats {
	uint64_t	epoch;		/* one more each send, never 0 */
	uint64_t	width;		/* every buffer of the epoch's */
	uint64_t	height;
	uint64_t	rdev;		/* dom0's render node, st_rdev */
	uint64_t	format;		/* BUS_BUF_XRGB8888 */
	uint64_t	n;		/* 0 to 16; 0: no dma-buf, copy */
	uint64_t	modifier[BUS_BUF_MODIFIERS];	/* past n: 0 */
};

/* BUS_MSG_BUF_ADD: a buffer of the epoch, its dma-buf fd beside it */
struct bus_buf_add {
	uint64_t	epoch;
	uint64_t	serial;		/* above every one sent before */
	uint64_t	width;		/* the epoch's */
	uint64_t	height;
	uint64_t	format;		/* BUS_BUF_XRGB8888 */
	uint64_t	modifier;
	uint64_t	planes;		/* 1 to 4, all in the one fd */
	uint64_t	offset[BUS_BUF_PLANES];	/* past planes: 0 */
	uint64_t	stride[BUS_BUF_PLANES];	/* past planes: 0 */
	uint64_t	res;		/* a VM's resource; a container's 0 */
};

/* BUS_MSG_BUF_PICK: the modifier of the epoch the session renders, or none */
struct bus_buf_pick {
	uint64_t	epoch;
	uint64_t	n;		/* 1; 0: none, the session copies */
	uint64_t	modifier;	/* one of the epoch's; n 0: 0 */
};

/* BUS_MSG_BUF_GIVE: struct bus_buf_add, the fd dom0's, res 0 */

/* A damaged rect, in frame coordinates. */
struct bus_buf_rect {
	uint64_t	x, y, w, h;
};

/* BUS_MSG_BUF_FRAME: a finished frame, by its buffer's serial */
struct bus_buf_frame {
	uint64_t		serial;
	uint64_t		n;	/* 0 to 16; 0: the whole frame */
	struct bus_buf_rect	damage[BUS_BUF_DAMAGE];	/* past n: 0 */
};

/* BUS_MSG_BUF_REMOVE: a serial the session takes back */
struct bus_buf_remove {
	uint64_t	serial;
};

/* BUS_MSG_BUF_RELEASE: serials dom0 no longer shows */
struct bus_buf_release {
	uint64_t	n;		/* 1 to 4 */
	uint64_t	serial[BUS_BUF_LIVE];	/* past n: 0 */
};

#define BUS_SCENE_ITEMS_MAX	256	/* items in a frame */
#define BUS_SCENE_CHUNK		16	/* items in one SCENE_ITEMS */
#define BUS_SCENE_DAMAGE	32	/* damage boxes in a SCENE */
#define BUS_SCENE_OUTPUTS	16	/* outputs, 1 to 16 */
#define BUS_SCENE_SRC_MAX	(1ULL << 32)	/* ids 1 to 2^32 - 1 */
#define BUS_SCENE_SCALE_MAX	8000	/* scale in thousandths */
#define BUS_BUF_ARGB8888	0x34325241	/* DRM_FORMAT_ARGB8888 */
#define BUS_SRC_DMABUF		1
#define BUS_SRC_SHM		2
/*
 * An import: no descriptor, the id one dom0 imported into the screen's
 * vmm-gfx, 1 to 2^31 - 1, and size the dma-buf's, IMPORT's, a multiple
 * of the page.
 */
#define BUS_SRC_IMPORT		3
#define BUS_SRC_IMPORT_MAX	(1ULL << 31)	/* ids 1 to 2^31 - 1 */
#define BUS_SRC_PAGE		4096
#define BUS_ITEM_SRC		1
#define BUS_ITEM_RECT		2

/* BUS_MSG_SCREEN_OUTPUT: an output's epoch for the screen */
struct bus_screen_output {
	uint64_t	output;		/* 1 to BUS_SCENE_OUTPUTS */
	uint64_t	epoch;		/* never 0, unique across outputs */
	uint64_t	width;		/* the mode's, the frame's */
	uint64_t	height;
	uint64_t	transform;	/* WL_OUTPUT_TRANSFORM_*, 0 to 7 */
	uint64_t	scale;		/* thousandths, 1 to 8000 */
	uint64_t	rdev;		/* dom0's render node, st_rdev */
	uint64_t	format;		/* BUS_BUF_XRGB8888 */
	uint64_t	n;		/* 0 to 16; 0: the screen copies */
	uint64_t	modifier[BUS_BUF_MODIFIERS];	/* past n: 0 */
};

/*
 * BUS_MSG_SRC_ADD: a source by id, its descriptor beside it; an import's
 * with none
 */
struct bus_src_add {
	uint64_t	id;		/* 1 to 2^32 - 1, not one held */
	uint64_t	kind;		/* BUS_SRC_DMABUF, _SHM or _IMPORT */
	uint64_t	width;
	uint64_t	height;
	uint64_t	format;		/* XRGB8888 or ARGB8888 */
	uint64_t	modifier;	/* shared memory: 0, linear */
	uint64_t	planes;		/* 1 to 4; shared memory: 1 */
	uint64_t	offset[BUS_BUF_PLANES];	/* past planes: 0 */
	uint64_t	stride[BUS_BUF_PLANES];	/* past planes: 0 */
	uint64_t	size;		/* an import's bytes; else 0 */
};

/* BUS_MSG_SRC_DROP */
struct bus_src_drop {
	uint64_t	id;
};

/*
 * One item of a frame, drawn in order: a source's box, or a solid
 * rectangle.  Every box is in the frame's own pixels, after the
 * output's scale and transform; transform is the one the screen
 * draws the source with, the source's and the output's together.
 */
struct bus_scene_item {
	uint64_t	kind;		/* BUS_ITEM_SRC or BUS_ITEM_RECT */
	uint64_t	id;		/* the source's; a rectangle's 0 */
	uint64_t	sx, sy, sw, sh;	/* in the source; a rectangle's 0 */
	uint64_t	x, y, w, h;	/* in the frame */
	uint64_t	transform;	/* 0 to 7; a rectangle's 0 */
	uint64_t	alpha;		/* 0 to 65535 */
	uint64_t	filter;		/* 0 bilinear, 1 nearest */
	uint64_t	opaque;		/* 0 or 1 */
	uint64_t	color;		/* a rectangle's RGBA, 16 bits each */
};

/* BUS_MSG_SCENE_ITEMS: items first to first + n - 1 of a frame */
struct bus_scene_items {
	uint64_t		output;
	uint64_t		seq;	/* the frame's, never 0 */
	uint64_t		first;
	uint64_t		n;	/* 1 to BUS_SCENE_CHUNK */
	struct bus_scene_item	item[BUS_SCENE_CHUNK];	/* past n: 0 */
};

/* BUS_MSG_SCENE: a frame's end, its item count and damage */
struct bus_scene {
	uint64_t		output;
	uint64_t		seq;
	uint64_t		items;	/* 0 to BUS_SCENE_ITEMS_MAX */
	uint64_t		n;	/* damage boxes, 0 to 32; 0: whole */
	struct bus_buf_rect	damage[BUS_SCENE_DAMAGE];	/* past n: 0 */
};

/*
 * BUS_MSG_SPAWN — compositor tells session to launch a program.
 * Command is a NUL-terminated string packed into uint64_t slots.
 * Max 256 bytes including the NUL.
 */
#define BUS_SPAWN_CMD_MAX	256
struct bus_spawn {
	uint64_t	ws;	/* target workspace: 0 = none, else idx + 1 */
	uint64_t	cmd[BUS_SPAWN_CMD_MAX / sizeof(uint64_t)];
};

/*
 * BUS_MSG_SPAWN_DONE -- a SPAWN's program is over, its leader reaped and
 * its process group empty, or none in it holding its output: the
 * leader's wait(2) status, 0 to 0xffff.  One for each SPAWN; at once for
 * one that was not run, BUS_SPAWN_NOT_RUN (exit 127, as sh's for a
 * program it cannot run).  A disposable ends
 * only once its program is over and its last window closed
 * (bin/swm-wl/wl_session.c).
 */
#define BUS_SPAWN_NOT_RUN	0x7f00
struct bus_spawn_done {
	uint64_t	status;
};

/*
 * BUS_MSG_SPAWN_JOB -- job id runs argc words, len bytes of them, each
 * NUL-terminated, sent next in SPAWN_ARGs; CTL_SPAWN says the same of the
 * CTL_ARGs before it.  len is at most BUS_SPAWN_ARGV_MAX, what the
 * kernel's exec takes at its default stack (ARG_MAX), the environment's
 * room aside: what does not fit goes on stdin.
 */
#define BUS_SPAWN_ARGV_MAX	(1024 * 1024)
struct bus_spawn_job {
	uint64_t	id;
	uint64_t	argc;
	uint64_t	len;
};

/*
 * BUS_MSG_SPAWN_ARG, _IN, _OUT, BUS_MSG_CTL_ARG, _IN, _OUT -- n bytes of
 * a job's words, stdin or output, the rest zeros.  fd is 1 or 2 for an
 * OUT, the job's stdout or stderr, and 0 for the rest.  An ARG or an
 * OUT has 1 to BUS_SPAWN_CHUNK; an IN 0 to BUS_SPAWN_CHUNK, 0 the end of
 * the job's stdin.  A CTL_ARG has id 0: its job has none yet.
 */
#define BUS_SPAWN_CHUNK		1024
/*
 * The most of a job's stdin, and of its output, that one side sends the
 * other before it is taken (SPAWN_IN_TAKEN, SPAWN_OUT_TAKEN); what each
 * side holds for a job.
 */
#define BUS_SPAWN_WINDOW	(64 * 1024)
struct bus_spawn_data {
	uint64_t	id;
	uint64_t	fd;
	uint64_t	n;
	uint8_t		data[BUS_SPAWN_CHUNK];
};

/*
 * BUS_MSG_SPAWN_IN_TAKEN, _OUT_TAKEN -- n bytes of job id's stdin or
 * output taken: written to the job, or passed to the client.  n 1 to
 * BUS_SPAWN_WINDOW.
 */
struct bus_spawn_taken {
	uint64_t	id;
	uint64_t	n;
};

/*
 * BUS_MSG_OPEN -- open id's file, len bytes of type, in a disposable.
 * The type is printable, no space, NUL-terminated, zeros after it.  len
 * is at most BUS_OPEN_MAX: the disposable holds the file in its memory.
 * OPEN_DATA, FILE_IN are bus_spawn_data, fd 0; OPEN_TAKEN, FILE_TAKEN
 * bus_spawn_taken; OPEN_DONE bus_spawn_exit, status 0; OPEN_HERE and
 * FILE_FAILED bus_spawn_id; OPEN_OWN bus_open, id and len 0.
 */
#define BUS_OPEN_TYPE_MAX	128
#define BUS_OPEN_MAX		(1024ULL * 1024 * 1024)
#define BUS_OPEN_DIR		"/tmp/open"
#define BUS_OPEN_PATH		BUS_OPEN_DIR "/file"
#define BUS_OPEN_NO_VIEWER	0x8	/* OPEN_DONE's, with REFUSED */
struct bus_open {
	uint64_t	id;
	uint64_t	len;
	char		type[BUS_OPEN_TYPE_MAX];
};

/*
 * BUS_MSG_SPAWN_OWN -- job id's what: FILE_OUT, the newest file in
 * BUS_OPEN_DIR, as its stdout; CLIP_OUT, the CLIPBOARD's text as its
 * stdout; FILE_IN, its stdin to name in BUS_OWN_DIR of the user's home,
 * written as name.partial and named only at a whole end, never over a
 * file; CLIP_IN, its stdin, at most BUS_OWN_CLIP_MAX, the CLIPBOARD.  An
 * exit status 0 is done; any other, not.  name is FILE_IN's alone: 1 to
 * BUS_OWN_NAME_MAX - 1 bytes of [A-Za-z0-9._-], no '.' first,
 * NUL-terminated, zeros after; the compositor's, never a disposable's.
 */
#define BUS_OWN_FILE_OUT	1
#define BUS_OWN_CLIP_OUT	2
#define BUS_OWN_FILE_IN		3
#define BUS_OWN_CLIP_IN		4
#define BUS_OWN_NAME_MAX	64
#define BUS_OWN_DIR		"Downloads"
#define BUS_OWN_CLIP_MAX	(1024 * 1024)
struct bus_spawn_own {
	uint64_t	id;
	uint64_t	what;
	char		name[BUS_OWN_NAME_MAX];
};

/*
 * BUS_MSG_SPAWN_STOP, BUS_MSG_CTL_STOP, BUS_MSG_CTL_JOB -- a job by id;
 * BUS_MSG_CTL_APPROVE, BUS_MSG_CTL_REFUSE -- a client that waits, by
 * CTL_WAIT's id.
 */
struct bus_spawn_id {
	uint64_t	id;
};

/*
 * BUS_MSG_SPAWN_EXIT, BUS_MSG_CTL_EXIT -- the job is over: its wait(2)
 * status, or none (0) when it never ran (REFUSED) or its session went
 * away (LOST, the compositor's alone).  TIMEOUT, the compositor's alone:
 * its shape's session_timeout ended it; the status is its own, if any.
 * A session sends REFUSED and no other flag.
 */
#define BUS_SPAWN_REFUSED	0x1
#define BUS_SPAWN_LOST		0x2
#define BUS_SPAWN_TIMEOUT	0x4
#define BUS_SPAWN_FLAGS		0x7
struct bus_spawn_exit {
	uint64_t	id;
	uint64_t	status;	/* 0 to 0xffff */
	uint64_t	flags;	/* BUS_SPAWN_* */
};

/*
 * BUS_MSG_CTL_SESSION -- a session as F2 shows it: its name,
 * NUL-terminated, the rest zeros; its kind; up 1 while its daemon runs.
 */
#define BUS_CTL_NAME_MAX	64
#define BUS_CTL_KIND_NONE	0	/* a daemon, no isolation */
#define BUS_CTL_KIND_CONTAINER	1
#define BUS_CTL_KIND_VM		2
#define BUS_CTL_KIND_SHAPE	3	/* started for each job, then gone */
struct bus_ctl_session {
	char		name[BUS_CTL_NAME_MAX];
	uint64_t	kind;
	uint64_t	up;
};

/*
 * BUS_MSG_CTL_SPAWN -- a program for a session: argc words, len bytes,
 * in the CTL_ARGs before it (as SPAWN_JOB); in 1 when CTL_IN follows the
 * CTL_JOB, 0 for none.  With job not 0, the session is that job's, one
 * started for it too (a shape's), and session is all zeros: scrotwmctl
 * get and ls read what a job wrote, from where it runs.
 */
struct bus_ctl_spawn {
	char		session[BUS_CTL_NAME_MAX];
	uint64_t	argc;
	uint64_t	len;
	uint64_t	in;	/* 1: CTL_IN follows */
	uint64_t	job;	/* 0: by session */
};

/*
 * BUS_MSG_CTL_READ -- the bytes of job's entries of kind in the job
 * record, this run's (job_record.h: words, stdin, stdout, stderr,
 * files), read back by the compositor: answered by CTL_OUTs of id job,
 * fd 1, then CTL_DONE.  The record is root's; this is how its owner's
 * programs read it.
 */
#define BUS_CTL_READ_KIND_MAX	8	/* job_record.h's JREC_KIND_MAX */
struct bus_ctl_read {
	uint64_t	job;
	char		kind[BUS_CTL_READ_KIND_MAX];
};

/*
 * BUS_MSG_CTL_DONE -- a request's end: code BUS_CTL_OK, or why it was
 * refused, and a line that says so, NUL-terminated.
 */
#define BUS_CTL_OK		0
#define BUS_CTL_EBAD		1	/* a request that cannot be */
#define BUS_CTL_ENOSESSION	2	/* no such session, or not up */
#define BUS_CTL_ENOJOB		3	/* no such job */
#define BUS_CTL_EREFUSED	4	/* too long, too many, too old */
#define BUS_CTL_ENOCLIENT	5	/* no such client waits */
#define BUS_CTL_CODE_MAX	BUS_CTL_ENOCLIENT
#define BUS_CTL_WHY_MAX		120
struct bus_ctl_done {
	uint64_t	code;
	char		why[BUS_CTL_WHY_MAX];
};

/*
 * BUS_MSG_CTL_WAIT -- a client that waits for the user: its id, not 0,
 * never used again; its pid (SO_PEERCRED's); the program it runs, from
 * /proc/<pid>/exe, NUL-terminated, the rest zeros, cut at
 * BUS_CTL_EXE_MAX - 1 bytes.
 */
#define BUS_CTL_EXE_MAX		256
struct bus_ctl_wait {
	uint64_t	id;
	uint64_t	pid;
	char		exe[BUS_CTL_EXE_MAX];
};

/*
 * BUS_MSG_NET_PORT_ADD — a client's port.  A port is a /30 of the client
 * block, 100.64.0.0/10 (RFC 6598), as net_tap_plan carves it: the client
 * holds addr, the /30's .2, and the net VM holds addr - 1, its .1.  addr
 * is IPv4 in the low 32 bits, in the bus's order as every field: a.b.c.d
 * is a<<24 | b<<16 | c<<8 | d, and the receiver applies htonl.  A tag is
 * 1..BUS_NET_TAG_MAX on the wire; the switch has fewer ports
 * (NET_SWITCH_PORTS, a release constant, the same in the dom0 and in the
 * signed net VM image), which each validator takes as its bound.
 */
#define BUS_NET_TAG_MIN		1	/* VID 0, 4095 reserved */
#define BUS_NET_TAG_MAX		4094
#define BUS_NET_BLOCK		0x64400000U	/* 100.64.0.0 */
#define BUS_NET_BLOCK_BITS	10
#define BUS_NET_REACH_GUEST	2	/* the internet, not the LAN */
#define BUS_NET_REACH_LAN	3	/* the LAN, not the internet */
#define BUS_NET_REACH_FULL	4	/* both */
struct bus_net_port_add {
	uint64_t	tag;	/* the port, BUS_NET_TAG_MIN..MAX */
	uint64_t	addr;	/* the client's address, a /30's .2 */
	uint64_t	reach;	/* BUS_NET_REACH_* */
};

/* BUS_MSG_NET_PORT_DEL — the port is gone. */
struct bus_net_port_del {
	uint64_t	tag;
};

/* BUS_MSG_NET_PORT_DROPPED — the agent holds nothing of the tag. */
struct bus_net_port_dropped {
	uint64_t	tag;
};

/*
 * BUS_MSG_NET_TIME — op BUS_NET_TIME_OFFSET or _STEP; ns, d in
 * nanoseconds, an int64_t carried two's complement.
 */
#define BUS_NET_TIME_OFFSET	1
#define BUS_NET_TIME_STEP	2
struct bus_net_time {
	uint64_t	op;
	uint64_t	ns;
};

/*
 * A Wi-Fi network as a scan saw it: its SSID, 1 to BUS_WIFI_SSID_MAX
 * bytes, any bytes, the rest zeros (ssid_len 0: one that hides its
 * name); its security, BUS_WIFI_SEC_* or'd, never 0; its signal in dBm,
 * -127 to 0; the pad zeros.
 */
#define BUS_WIFI_SSID_MAX	32
#define BUS_WIFI_SEC_OPEN	0x1
#define BUS_WIFI_SEC_PSK	0x2	/* WPA2-PSK */
#define BUS_WIFI_SEC_SAE	0x4	/* WPA3-SAE */
#define BUS_WIFI_SEC_OTHER	0x8	/* enterprise, WEP: never joined */
#define BUS_WIFI_SEC_ALL	0xf
struct bus_wifi_net {
	uint8_t		ssid[BUS_WIFI_SSID_MAX];
	uint8_t		ssid_len;
	uint8_t		sec;
	int8_t		signal;
	uint8_t		pad[5];
};

/* BUS_MSG_NET_WIFI_SCAN — n networks, the strongest first; past n zeros. */
#define BUS_WIFI_SCAN_MAX	32
struct bus_net_wifi_scan {
	uint64_t		n;
	struct bus_wifi_net	net[BUS_WIFI_SCAN_MAX];
};

/*
 * BUS_MSG_NET_WIFI_LINK — the link's state, and the network it joins or
 * joined; zeros for OFF and DOWN.
 */
#define BUS_WIFI_LINK_OFF	1	/* no card, or none to join */
#define BUS_WIFI_LINK_JOINING	2
#define BUS_WIFI_LINK_UP	3
#define BUS_WIFI_LINK_FAILED	4	/* the key refused, or no answer */
#define BUS_WIFI_LINK_DOWN	5	/* the radio off, as F5 asked */
struct bus_net_wifi_link {
	uint64_t		state;
	struct bus_wifi_net	net;
};

/*
 * BUS_MSG_NET_UPLINK — the uplink's lease: none, every other field 0; or
 * held, for F5: its kind (BUS_NET_UPLINK_WIRED or _WIFI), its address
 * and mask, its router (0: no default route) and its name servers, ndns
 * of them, the rest 0; and serve, the one the clients' resolver goes to
 * now, net_dns's or one of the lease's (0: none); network order.  With
 * a lease, multihome's standby (BUS_NET_MODE_BOTH): the other link's
 * kind, address, mask and router, all 0 when it holds none.  at and
 * sb_at: the NIC each lease is on, its PCI function in the net VM, as
 * NET_STATS names it (slot << 3 | function), 0 not known; sb_at 0 with
 * no standby.  At minor 11 the message is this long; the relay takes
 * no net VM below it, the two one release.
 */
#define BUS_NET_UPLINK_NONE	1
#define BUS_NET_UPLINK_LEASE	2
#define BUS_NET_UPLINK_DNS	3
#define BUS_NET_UPLINK_WIRED	1
#define BUS_NET_UPLINK_WIFI	2
struct bus_net_uplink {
	uint64_t	state;
	uint32_t	addr;
	uint32_t	mask;
	uint32_t	router;
	uint32_t	ndns;
	uint32_t	dns[BUS_NET_UPLINK_DNS];
	uint32_t	kind;
	uint32_t	serve;
	uint8_t		at;
	uint8_t		sb_at;
	uint16_t	pad;
	uint32_t	sb_kind;
	uint32_t	sb_addr;
	uint32_t	sb_mask;
	uint32_t	sb_router;
};
_Static_assert(sizeof(struct bus_net_uplink) == 64, "the uplink is packed");

/*
 * BUS_MSG_NET_STATS -- the net VM's counters at ms, its CLOCK_MONOTONIC
 * then: the uplink's own, each switch port's, its VLAN device in the
 * net VM, rx and tx as the session sees them (the device's tx is the
 * session's rx), and each NIC's.  Each count carries its device's
 * ifindex: a new one is a new device, its counters from 0.  drops: the
 * device's rx_dropped and tx_dropped.  held is a bit array, bit tag - 1
 * (isset), padded to 64-bit words; a port whose bit is not in it, and
 * the uplink with uplink 0, are zeros.  BUS_NET_STATS_PORTS is the
 * switch's NET_SWITCH_PORTS.
 *
 * nic: each network function the net VM has a device of, nnic of them,
 * by at, its PCI function in the net VM, on bus 0: slot << 3 | function,
 * not 0 and each its own -- where the VMM put it (vfio_place.h), so the
 * monitor names the same function by it; a count not read is zeros.
 * Past nnic, zeros.  BUS_NET_STATS_NICS is the VMM's most functions.
 */
#define BUS_NET_STATS_PORTS	258
#define BUS_NET_STATS_HELD	(howmany(BUS_NET_STATS_PORTS, 64) * 8)
#define BUS_NET_STATS_NICS	8
struct bus_net_count {
	uint64_t	ifindex;	/* not 0 */
	uint64_t	rx_bytes;
	uint64_t	rx_pkts;
	uint64_t	tx_bytes;
	uint64_t	tx_pkts;
	uint64_t	drops;
};
struct bus_net_nic {
	uint64_t		at;		/* slot << 3 | function */
	struct bus_net_count	c;
};
struct bus_net_stats {
	uint64_t		ms;
	uint64_t		uplink;		/* 1: up counted; 0 none */
	uint8_t			held[BUS_NET_STATS_HELD]; /* bit tag - 1 */
	struct bus_net_count	up;
	struct bus_net_count	port[BUS_NET_STATS_PORTS];
	uint64_t		nnic;		/* <= BUS_NET_STATS_NICS */
	struct bus_net_nic	nic[BUS_NET_STATS_NICS];
};
_Static_assert(sizeof(struct bus_net_count) == 48 &&
    sizeof(struct bus_net_stats) == 16 + BUS_NET_STATS_HELD +
    48 * (1 + BUS_NET_STATS_PORTS) +
    8 + 56 * BUS_NET_STATS_NICS, "the counters are packed");

/*
 * BUS_MSG_DEV_USB -- a USB device in dev.vm as its sysfs has it: its
 * port ("1-2", a hub's "1-2.3"), the attributes of the dom0's stamp in
 * its order, as sysfs prints them -- idVendor, idProduct and bcdDevice,
 * four hex digits each, the class triple two each -- then its serial,
 * manufacturer and product strings, "" when it has none, and whether it
 * is authorized.  Each NUL-terminated, every byte after it 0.  Whether
 * the port is a port's name is the receiver's check (sys_usb_port_ok).
 */
#define BUS_DEV_PORT		32	/* a port's name: SYS_USB_PORT */
#define BUS_DEV_ATTR		8
#define BUS_DEV_ATTRS		6
#define BUS_DEV_VENDOR		0	/* attr's */
#define BUS_DEV_PRODUCT		1
#define BUS_DEV_CLASS		3	/* then the subclass, the protocol */
#define BUS_DEV_STR		256
#define BUS_DEV_STRS		3
#define BUS_DEV_MAKER		1	/* str's: the serial first */
#define BUS_DEV_NAME		2
struct bus_dev_usb {
	char		port[BUS_DEV_PORT];
	char		attr[BUS_DEV_ATTRS][BUS_DEV_ATTR];
	char		str[BUS_DEV_STRS][BUS_DEV_STR];
	uint64_t	authorized;	/* 0 or 1 */
};

/* BUS_MSG_DEV_GONE -- the device at port removed. */
struct bus_dev_gone {
	char		port[BUS_DEV_PORT];
};

/*
 * BUS_MSG_DEV_AUTH -- the device at port, while it is id (idVendor << 16
 * | idProduct, not 0), authorized (on 1) or not (on 0).
 */
struct bus_dev_auth {
	char		port[BUS_DEV_PORT];
	uint64_t	id;
	uint64_t	on;
};
/*
 * BUS_MSG_DEV_INPUT -- n events, as evdev reads them, past n zeros: a
 * key or a button pressed (value 1) or released (0), code at most
 * BUS_DEV_KEY_MAX; a motion or a wheel (REL_X, REL_Y, REL_WHEEL,
 * REL_HWHEEL), at most BUS_DEV_REL_MAX either way; a frame's end
 * (SYN_REPORT, 0).  Linux's
 * codes, named here so the bus needs no Linux header.
 */
#define BUS_DEV_EVENTS		32
#define BUS_EV_SYN		0
#define BUS_EV_KEY		1
#define BUS_EV_REL		2
#define BUS_REL_X		0
#define BUS_REL_Y		1
#define BUS_REL_HWHEEL		6
#define BUS_REL_WHEEL		8
#define BUS_DEV_KEY_MAX		0x2ff
#define BUS_DEV_REL_MAX		32767	/* a motion's or a wheel's, either way */
struct bus_dev_event {
	uint16_t	type;		/* BUS_EV_* */
	uint16_t	code;
	int32_t		value;
};
struct bus_dev_input {
	uint64_t		n;	/* 1 to BUS_DEV_EVENTS */
	struct bus_dev_event	ev[BUS_DEV_EVENTS];
};
_Static_assert(sizeof(struct bus_dev_event) == 8 &&
    sizeof(struct bus_dev_input) == 8 + 8 * BUS_DEV_EVENTS,
    "the input message is packed");
_Static_assert(sizeof(struct bus_dev_usb) == BUS_DEV_PORT + BUS_DEV_ATTRS *
    BUS_DEV_ATTR + BUS_DEV_STRS * BUS_DEV_STR + 8 &&
    sizeof(struct bus_dev_gone) == BUS_DEV_PORT &&
    sizeof(struct bus_dev_auth) == BUS_DEV_PORT + 16,
    "the device messages are packed");

/*
 * BUS_MSG_DEV_LINK, BUS_MSG_NET_DEVVM_LINK -- dev.vm's USB network
 * adapter, the one it joins to its port: its MAC as the adapter has it,
 * its carrier (0 or 1) and its speed in Mbit/s (0 unknown, at most
 * BUS_DEV_LINK_MBPS).  No adapter: all zeros.  Whether the MAC is one a
 * link may take is the net VM's check.
 */
#define BUS_DEV_LINK_MAC	6
#define BUS_DEV_LINK_MBPS	400000
struct bus_dev_link {
	uint8_t		mac[BUS_DEV_LINK_MAC];
	uint8_t		pad[2];
	uint32_t	carrier;
	uint32_t	mbps;
};
_Static_assert(sizeof(struct bus_dev_link) == 16, "the link is packed");

/*
 * BUS_MSG_NET_UPLINK_MODE -- which of wired and Wi-Fi, both in the net
 * VM, carries the uplink, wired any of its wired NICs with a cable in:
 * WIRED, wired while a cable has carrier, else Wi-Fi; WIFI, Wi-Fi while
 * it is joined, else wired; WIRED_ONLY and WIFI_ONLY, that one alone;
 * BOTH, multihome: each holds a lease, wired carries while its cable
 * has carrier, else Wi-Fi at once, with no new lease to wait for.
 * devvm 1: dev.vm's link, when the net VM has it, is the first of the
 * wired links and counts as one; 0, the last, after Wi-Fi too.
 */
#define BUS_NET_MODE_WIRED	0
#define BUS_NET_MODE_WIFI	1
#define BUS_NET_MODE_WIRED_ONLY	2
#define BUS_NET_MODE_WIFI_ONLY	3
#define BUS_NET_MODE_BOTH	4
#define BUS_NET_MODE_MAX	BUS_NET_MODE_BOTH
struct bus_net_uplink_mode {
	uint64_t	mode;
	uint64_t	devvm;
};

/*
 * BUS_MSG_NET_WIFI_JOIN — the network to join and its key: NONE, leave
 * and join none, every field 0 but BUS_WIFI_RADIO_OFF, which turns the
 * radio off until the next JOIN without it; PSK, the 32-byte PMK; SAE,
 * the password, 8 to BUS_WIFI_KEY_MAX printable bytes.  ssid 1 to 32 bytes;
 * BUS_WIFI_HIDDEN asks for it by name.  The key past key_len zeros.
 */
#define BUS_WIFI_JOIN_NONE	0
#define BUS_WIFI_JOIN_PSK	1
#define BUS_WIFI_JOIN_SAE	2
#define BUS_WIFI_PMK_LEN	32
#define BUS_WIFI_KEY_MIN	8
#define BUS_WIFI_KEY_MAX	96
#define BUS_WIFI_HIDDEN		0x1
#define BUS_WIFI_RADIO_OFF	0x2	/* NONE's alone */
struct bus_net_wifi_join {
	uint64_t	kind;
	uint64_t	flags;
	uint64_t	ssid_len;
	uint64_t	key_len;
	uint8_t		ssid[BUS_WIFI_SSID_MAX];
	uint8_t		key[BUS_WIFI_KEY_MAX];
};

/* --- Union for dispatch -------------------------------------------------- */

struct bus_msg {
	struct bus_hdr	hdr;
	union {
		struct bus_hello		hello;
		struct bus_hello_ack		hello_ack;
		struct bus_surface_create	surface_create;
		struct bus_surface_damage	surface_damage;
		struct bus_surface_resize	surface_resize;
		struct bus_surface_meta		surface_meta;
		struct bus_surface_request	surface_request;
		struct bus_menu			menu;
		struct bus_surface_configure	surface_configure;
		struct bus_surface_destroy	surface_destroy;
		struct bus_surface_close	surface_close;
		struct bus_frame_damage		frame_damage;
		struct bus_output_size		output_size;
		struct bus_key			key;
		struct bus_pointer		pointer;
		struct bus_enter_leave		enter_leave;
		struct bus_scroll		scroll;
		struct bus_keymap		keymap;
		struct bus_clip_sync		clip_sync;
		struct bus_shm_create		shm_create;
		struct bus_shm_destroy		shm_destroy;
		struct bus_buf_formats		buf_formats;
		struct bus_buf_add		buf_add;
		struct bus_buf_frame		buf_frame;
		struct bus_buf_remove		buf_remove;
		struct bus_buf_release		buf_release;
		struct bus_buf_pick		buf_pick;
		struct bus_buf_add		buf_give;
		struct bus_screen_output	screen_output;
		struct bus_src_add		src_add;
		struct bus_src_drop		src_drop;
		struct bus_scene_items		scene_items;
		struct bus_scene		scene;
		struct bus_spawn		spawn;
		struct bus_spawn_done		spawn_done;
		struct bus_spawn_job		spawn_job;
		struct bus_spawn_data		spawn_arg;
		struct bus_spawn_data		spawn_in;
		struct bus_spawn_data		spawn_out;
		struct bus_spawn_taken		spawn_in_taken;
		struct bus_spawn_taken		spawn_out_taken;
		struct bus_spawn_id		spawn_stop;
		struct bus_spawn_exit		spawn_exit;
		struct bus_open			open;
		struct bus_spawn_data		open_data;
		struct bus_spawn_taken		open_taken;
		struct bus_spawn_exit		open_done;
		struct bus_spawn_data		file_in;
		struct bus_spawn_taken		file_taken;
		struct bus_spawn_id		file_failed;
		struct bus_spawn_id		open_here;
		struct bus_open			open_own;
		struct bus_spawn_own		spawn_own;
		struct bus_ctl_session		ctl_session;
		struct bus_ctl_spawn		ctl_spawn;
		struct bus_spawn_data		ctl_arg;
		struct bus_ctl_read		ctl_read;
		struct bus_spawn_data		ctl_in;
		struct bus_spawn_data		ctl_out;
		struct bus_spawn_id		ctl_stop;
		struct bus_spawn_id		ctl_job;
		struct bus_spawn_exit		ctl_exit;
		struct bus_ctl_done		ctl_done;
		struct bus_ctl_wait		ctl_wait;
		struct bus_spawn_id		ctl_approve;
		struct bus_spawn_id		ctl_refuse;
		struct bus_net_port_add		net_port_add;
		struct bus_net_port_del		net_port_del;
		struct bus_net_port_dropped	net_port_dropped;
		struct bus_net_time		net_time;
		struct bus_net_wifi_scan	net_wifi_scan;
		struct bus_net_wifi_link	net_wifi_link;
		struct bus_net_wifi_join	net_wifi_join;
		struct bus_net_uplink		net_uplink;
		struct bus_net_uplink_mode	net_uplink_mode;
		struct bus_net_stats		net_stats;
		struct bus_dev_usb		dev_usb;
		struct bus_dev_gone		dev_gone;
		struct bus_dev_auth		dev_auth;
		struct bus_dev_input		dev_input;
		struct bus_dev_link		dev_link;
	} u;
};
_Static_assert(sizeof(struct bus_wifi_net) == 40 &&
    sizeof(struct bus_net_wifi_scan) == 8 + BUS_WIFI_SCAN_MAX * 40 &&
    sizeof(struct bus_net_wifi_link) == 48 &&
    sizeof(struct bus_net_wifi_join) == 4 * 8 + BUS_WIFI_SSID_MAX +
    BUS_WIFI_KEY_MAX, "the Wi-Fi messages are packed");

/* Compile-time check: union must hold the largest payload. */
_Static_assert(sizeof(((struct bus_msg *)0)->u) >=
    sizeof(struct bus_spawn),
    "bus_msg union too small for largest payload");
_Static_assert(sizeof(struct bus_spawn) == 8 + BUS_SPAWN_CMD_MAX &&
    sizeof(struct bus_spawn_job) == 3 * 8 &&
    sizeof(struct bus_spawn_data) == 3 * 8 + BUS_SPAWN_CHUNK &&
    sizeof(struct bus_spawn_taken) == 2 * 8 &&
    sizeof(struct bus_spawn_exit) == 3 * 8 &&
    sizeof(struct bus_open) == 2 * 8 + BUS_OPEN_TYPE_MAX &&
    sizeof(struct bus_ctl_session) == BUS_CTL_NAME_MAX + 2 * 8 &&
    sizeof(struct bus_ctl_spawn) == BUS_CTL_NAME_MAX + 4 * 8 &&
    sizeof(struct bus_ctl_read) == 8 + BUS_CTL_READ_KIND_MAX &&
    sizeof(struct bus_ctl_done) == 8 + BUS_CTL_WHY_MAX &&
    sizeof(struct bus_ctl_wait) == 2 * 8 + BUS_CTL_EXE_MAX,
    "the spawn's and the control socket's messages are packed");
_Static_assert(sizeof(((struct bus_msg *)0)->u) >=
    sizeof(struct bus_spawn_data),
    "bus_msg union too small for spawn_data");
_Static_assert(sizeof(((struct bus_msg *)0)->u) >=
    sizeof(struct bus_surface_meta),
    "bus_msg union too small for surface_meta");
_Static_assert(sizeof(((struct bus_msg *)0)->u) >=
    sizeof(struct bus_buf_frame),
    "bus_msg union too small for buf_frame");
_Static_assert(sizeof(struct bus_buf_frame) == (2 + 4 * BUS_BUF_DAMAGE) * 8 &&
    sizeof(struct bus_buf_add) == (8 + 2 * BUS_BUF_PLANES) * 8 &&
    sizeof(struct bus_buf_release) == (1 + BUS_BUF_LIVE) * 8 &&
    sizeof(struct bus_buf_remove) == 8 &&
    sizeof(struct bus_buf_pick) == 3 * 8 &&
    sizeof(struct bus_buf_formats) == (6 + BUS_BUF_MODIFIERS) * 8,
    "the GPU buffer messages are packed");
_Static_assert(sizeof(struct bus_scene_item) == 15 * 8 &&
    sizeof(struct bus_scene_items) == 4 * 8 + BUS_SCENE_CHUNK * 15 * 8 &&
    sizeof(struct bus_scene) == 4 * 8 + BUS_SCENE_DAMAGE * 4 * 8 &&
    sizeof(struct bus_screen_output) == (9 + BUS_BUF_MODIFIERS) * 8 &&
    sizeof(struct bus_src_add) == (8 + 2 * BUS_BUF_PLANES) * 8 &&
    sizeof(struct bus_src_drop) == 8,
    "the scene's messages are packed");

/* --- Message direction --------------------------------------------------- */

/*
 * Direction flags for message type enforcement.  Each message type
 * has a fixed direction.  bus_conn uses these to reject messages
 * from the wrong peer (e.g., a session sending SHUTDOWN).
 */
#define BUS_DIR_TO_SESSION	0x01	/* compositor → session */
#define BUS_DIR_TO_COMPOSITOR	0x02	/* session → compositor */
#define BUS_DIR_CTL_TO_SERVER	0x04	/* control client → compositor */
#define BUS_DIR_CTL_TO_CLIENT	0x08	/* compositor → control client */
#define BUS_DIR_BIDIR		0x0f	/* every way: the handshake, PING */

/* --- Surface limits ------------------------------------------------------ */

#define BUS_SURFACE_MAX_DIM	16384	/* 16K pixels */

/* --- Shared memory limits ------------------------------------------------ */

#define BUS_SHM_MAX_SIZE	(256ULL * 1024 * 1024)	/* 256 MiB per region */

/*
 * The one region size a session draws into — a daemon's memfd and a
 * VM's pixel window alike, one composited output frame at offset 0.
 * 4096x2160 at four bytes a pixel is 35,389,440, so sixty-four
 * mebibytes covers the largest output we claim with room to spare.
 * One number on both sides, so a guest's window is never smaller
 * than the frame its compositor was built to ship.
 */
#define BUS_SHM_REGION_SIZE	(64ULL * 1024 * 1024)
_Static_assert(BUS_SHM_REGION_SIZE <= BUS_SHM_MAX_SIZE,
    "the region outgrows what SHM_CREATE may announce");

/* --- Validation ---------------------------------------------------------- */

/*
 * Returns 0 if the header is valid, -1 otherwise.
 * Checks: known type, len matches expected payload size, len not
 * exceeding max_len (to prevent controlled allocation).
 */
int	bus_msg_validate(const struct bus_hdr *hdr, uint64_t max_len);

/*
 * Returns the expected payload length in bytes for a given message
 * type.  Returns 0 and sets *valid to 0 for unknown types.
 * If valid is NULL, it is not set.
 */
uint64_t	bus_msg_payload_len(uint64_t type, int *valid);

/*
 * Returns a static string name for a message type, or "UNKNOWN".
 */
const char	*bus_msg_type_name(uint64_t type);

/*
 * Returns the direction flags (BUS_DIR_*) for a message type.
 * Returns 0 for unknown types.
 */
int		bus_msg_direction(uint64_t type);

/*
 * Validate a SURFACE_CREATE payload.  Checks that width/height are
 * 1..BUS_SURFACE_MAX_DIM, format is known, and surface_id is non-zero.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_surface_create(
		    const struct bus_surface_create *sc);

/*
 * Validate a SHM_CREATE payload.  Checks that shm_id is non-zero
 * and size is 1..BUS_SHM_MAX_SIZE.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_shm_create(
		    const struct bus_shm_create *sc);

/*
 * Validate a SURFACE_META payload.  Checks that surface_id is
 * non-zero and both strings are NUL-terminated within their buffers.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_surface_meta(
		    const struct bus_surface_meta *sm);

/*
 * Validate a SURFACE_REQUEST payload.  Checks that surface_id is
 * non-zero, request is a known BUS_REQ_*, and value is 0 or 1.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_menu(const struct bus_menu *);
int		bus_msg_validate_surface_request(
		    const struct bus_surface_request *sr);

/*
 * Validate an OUTPUT_SIZE payload.  Both dimensions must be in
 * 1..BUS_SURFACE_MAX_DIM.  Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_output_size(
		    const struct bus_output_size *os);

/*
 * Validate a KEYMAP payload.  size must be 1..BUS_KEYMAP_MAX.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_keymap(const struct bus_keymap *km);

/*
 * Validate a CLIP_SYNC payload: on is 0 or 1.  Returns 0 if valid, -1
 * otherwise.
 */
int		bus_msg_validate_clip_sync(const struct bus_clip_sync *cs);

/*
 * Validate a NET_PORT_ADD payload: tag in BUS_NET_TAG_MIN..maxtag (at
 * most BUS_NET_TAG_MAX, or nothing passes); addr inside the client block
 * (so within 32 bits), a /30's .2; reach BUS_NET_REACH_GUEST, _LAN or
 * _FULL.  A stateless check: that addr is the tag's plan, and what the
 * receiver holds, are the receiver's.  Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_net_port_add(
		    const struct bus_net_port_add *pa, uint64_t maxtag);

/*
 * Validate a NET_PORT_DEL or NET_PORT_DROPPED payload: tag in
 * BUS_NET_TAG_MIN..maxtag, as above.  Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_net_port_del(
		    const struct bus_net_port_del *pd, uint64_t maxtag);
int		bus_msg_validate_net_port_dropped(
		    const struct bus_net_port_dropped *pd, uint64_t maxtag);

/*
 * Validate a NET_TIME payload: op BUS_NET_TIME_OFFSET or _STEP; any ns
 * (its bounds are the monitor's).  Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_net_time(const struct bus_net_time *nt);

/*
 * Validate the Wi-Fi messages, each field's bounds as above: SCAN, n
 * 0..BUS_WIFI_SCAN_MAX and each network of n one, past n zeros; LINK, a
 * state, its network one, or zeros for OFF; JOIN, by its kind.  0 if
 * valid, -1 otherwise.
 */
int		bus_msg_validate_net_wifi_scan(
		    const struct bus_net_wifi_scan *ws);
int		bus_msg_validate_net_wifi_link(
		    const struct bus_net_wifi_link *wl);
int		bus_msg_validate_net_wifi_join(
		    const struct bus_net_wifi_join *wj);
/*
 * Two SSIDs in order, byte by byte, the shorter first where one begins
 * the other: <0, 0 (one SSID), >0.  The one place an SSID is compared.
 */
int		bus_wifi_ssid_cmp(const uint8_t *a, size_t alen,
		    const uint8_t *b, size_t blen);
/* NET_UPLINK: its state one.  0 if valid, -1 otherwise. */
int		bus_msg_validate_net_uplink(const struct bus_net_uplink *u);
int		bus_msg_validate_net_uplink_mode(
		    const struct bus_net_uplink_mode *m);
/*
 * NET_STATS: held within the ports, an ifindex for each count held and
 * the uplink's when counted, every other count zeros; nnic within the
 * NICs, each its at, 1 to 255 and none twice, and its count read (an
 * ifindex) or zeros, every NIC past nnic zeros.  0 or -1.
 */
int		bus_msg_validate_net_stats(const struct bus_net_stats *s);
/* A mode in words, "wired first"; "?" past BUS_NET_MODE_MAX. */
const char	*bus_net_mode_name(uint64_t mode);

/*
 * Validate the GPU buffer messages, each field's bounds alone (what the
 * receiver holds -- the epoch, the live serials -- is its own check):
 * BUF_FORMATS: epoch not 0; width and height 1..BUS_SURFACE_MAX_DIM;
 * format XRGB8888; n 0..16, the modifiers past n 0.  BUF_ADD: epoch and
 * serial not 0; the size as above; format XRGB8888; planes 1..4, each
 * plane's stride not 0, offset and stride past planes 0; res
 * 0..2^32-1, virtio-gpu's range (which of 0 and not 0 a session may
 * send is the receiver's check, by its kind).
 * BUF_FRAME, against the epoch's width and height: serial not 0; n
 * 0..16; each rect of n not empty and inside, the rects past n 0.
 * BUF_REMOVE: serial not 0.  BUF_RELEASE: n 1..4, each serial of n not
 * 0, past n 0.  BUF_PICK: epoch not 0; n 0 or 1, modifier 0
 * when n is 0 (which modifiers the epoch offered is the receiver's
 * check).  BUF_GIVE is checked as BUF_ADD.  Each 0 if valid, -1
 * otherwise.
 */
int		bus_msg_validate_buf_formats(
		    const struct bus_buf_formats *bf);
int		bus_msg_validate_buf_add(const struct bus_buf_add *ba);
int		bus_msg_validate_buf_frame(const struct bus_buf_frame *fr,
		    uint64_t width, uint64_t height);
int		bus_msg_validate_buf_remove(const struct bus_buf_remove *br);
int		bus_msg_validate_buf_release(
		    const struct bus_buf_release *rl);
int		bus_msg_validate_buf_pick(const struct bus_buf_pick *bp);

/*
 * Validate the scene's messages, each field's bounds alone (what the
 * receiver holds -- the epoch, the ids, the frame so far -- is its own
 * check).  SCREEN_OUTPUT: output 1..16, epoch not 0, size as
 * BUF_FORMATS, transform 0..7, scale 1..8000, format XRGB8888, n
 * 0..16 and the modifiers past n 0.  SRC_ADD: id 1..2^32-1, kind
 * dma-buf or shared memory, size as BUF_FORMATS, XRGB8888 or
 * ARGB8888, planes 1..4 (shared memory: 1, modifier 0, its stride at
 * least width * 4), each plane's stride not 0 and past planes 0.
 * SRC_DROP: id 1..2^32-1.  SCENE_ITEMS, against the output's frame of
 * width by height: output 1..16, seq not 0, n 1..16, first + n at most
 * BUS_SCENE_ITEMS_MAX; each item of n a source (id 1..2^32-1, its
 * source box not empty and inside 32 bits, transform 0..7, color 0)
 * or a rectangle (id, source box, transform and filter 0), its box not
 * empty and inside the frame, alpha 0..65535, filter and opaque 0 or
 * 1; the items past n 0.  SCENE, against the frame: output 1..16, seq
 * not 0, items 0..256, n 0..32, each damage box of n not empty and
 * inside, past n 0.  Each 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_screen_output(
		    const struct bus_screen_output *so);
int		bus_msg_validate_src_add(const struct bus_src_add *sa);
int		bus_msg_validate_src_drop(const struct bus_src_drop *sd);
int		bus_msg_validate_scene_items(const struct bus_scene_items *si,
		    uint64_t width, uint64_t height);
int		bus_msg_validate_scene(const struct bus_scene *sc,
		    uint64_t width, uint64_t height);

/*
 * Validate the spawn's messages, each field's bounds alone (which ids
 * were given is the receiver's check).  SPAWN: the command
 * NUL-terminated, not empty.  SPAWN_JOB: id not 0, argc 1..len, len
 * 1..BUS_SPAWN_ARGV_MAX.  SPAWN_ARG: id not 0, fd 0, n 1..BUS_SPAWN_CHUNK,
 * the bytes past n 0; CTL_ARG the same with id 0.  SPAWN_IN, CTL_IN: id
 * not 0, fd 0, n 0..BUS_SPAWN_CHUNK, the bytes past n 0; SPAWN_OUT,
 * CTL_OUT: fd 1 or 2, n at least 1, else the same.  SPAWN_IN_TAKEN,
 * SPAWN_OUT_TAKEN: id not 0, n 1..BUS_SPAWN_WINDOW.  SPAWN_STOP,
 * CTL_STOP, CTL_JOB: id not 0.  SPAWN_EXIT, CTL_EXIT: id not 0, no flag
 * outside flags_ok (a session's BUS_SPAWN_REFUSED alone), status
 * 0..0xffff, and 0 when REFUSED or LOST.  SPAWN_DONE: status
 * 0..0xffff.  Each 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_spawn(const struct bus_spawn *sp);
int		bus_msg_validate_spawn_job(const struct bus_spawn_job *sj);
int		bus_msg_validate_spawn_arg(const struct bus_spawn_data *d);
int		bus_msg_validate_ctl_arg(const struct bus_spawn_data *d);
int		bus_msg_validate_spawn_in(const struct bus_spawn_data *d);
int		bus_msg_validate_spawn_out(const struct bus_spawn_data *d);
int		bus_msg_validate_spawn_taken(const struct bus_spawn_taken *t);
int		bus_msg_validate_spawn_id(const struct bus_spawn_id *si);
int		bus_msg_validate_spawn_exit(const struct bus_spawn_exit *e,
		    uint64_t flags_ok);
int		bus_msg_validate_spawn_done(const struct bus_spawn_done *d);
/*
 * OPEN: id not 0, len 0..BUS_OPEN_MAX, type 1..BUS_OPEN_TYPE_MAX - 1
 * printable bytes, no space, NUL-terminated, zeros after.  The rest are
 * the spawn's: OPEN_DATA, FILE_IN as SPAWN_IN; OPEN_TAKEN, FILE_TAKEN as
 * SPAWN_IN_TAKEN; OPEN_DONE: id not 0, status 0, flags 0, REFUSED, or
 * REFUSED and NO_VIEWER; OPEN_HERE, FILE_FAILED as SPAWN_STOP; OPEN_OWN
 * as OPEN with id and len 0.  Each 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_open(const struct bus_open *o);
int		bus_msg_validate_open_done(const struct bus_spawn_exit *e);
int		bus_msg_validate_open_own(const struct bus_open *o);

/* SPAWN_OWN, as its comment says: 0 if valid, -1 otherwise. */
int		bus_msg_validate_spawn_own(const struct bus_spawn_own *o);

/*
 * Validate the control socket's messages.  CTL_SESSION: the name
 * NUL-terminated and not empty, the rest zeros; kind 0 to
 * BUS_CTL_KIND_SHAPE; up 0 or 1.  CTL_SPAWN: the session as CTL_SESSION's
 * name, or all zeros with a job; argc and len as SPAWN_JOB's; in 0 or 1.
 * CTL_DONE: code 0..BUS_CTL_CODE_MAX, why NUL-terminated.  CTL_WAIT: id
 * not 0, pid 1..INT_MAX, exe as CTL_SESSION's name.  Each 0 if valid, -1
 * otherwise.
 */
int		bus_msg_validate_ctl_session(const struct bus_ctl_session *cs);
int		bus_msg_validate_ctl_spawn(const struct bus_ctl_spawn *cs);
/* CTL_READ: job not 0, kind as CTL_SESSION's name. */
int		bus_msg_validate_ctl_read(const struct bus_ctl_read *cr);
int		bus_msg_validate_ctl_done(const struct bus_ctl_done *cd);
int		bus_msg_validate_ctl_wait(const struct bus_ctl_wait *cw);

/*
 * Whether words, len bytes, are argc words, each NUL-terminated, the last
 * byte the last one's NUL: SPAWN_JOB's and CTL_SPAWN's, once their ARGs
 * came.  A word may be empty.  0, or -1 when they are not.
 */
int		bus_spawn_words(const char *words, size_t len, uint64_t argc);

/*
 * The words of argv as one command for a session's /bin/sh -c, each in
 * single quotes, a quote inside as '\'': cmd, NUL-terminated, at most
 * BUS_SPAWN_CMD_MAX bytes.  0, or -1 when it does not fit (cmd then
 * holds no command).
 */
int		bus_spawn_cmd(char cmd[BUS_SPAWN_CMD_MAX], int argc,
		    char *const argv[]);

/*
 * Whether a message of type carries a descriptor: SHM_CREATE, BUF_ADD,
 * BUF_GIVE, SRC_ADD.
 */
int		bus_msg_carries_fd(uint64_t type);

/*
 * Which VM alone sends type: the net VM's agent NET_PORT_DROPPED,
 * NET_TIME, NET_WIFI_SCAN, NET_WIFI_LINK, NET_UPLINK and NET_STATS
 * (BUS_VM_NET); dev.vm's PID 1 DEV_USB, DEV_GONE and DEV_INPUT
 * (BUS_VM_DEV); 0 for
 * any other.  Any other session that sends one loses its bus.
 */
#define BUS_VM_NET	1
#define BUS_VM_DEV	2
int		bus_msg_vm_only(uint64_t type);

/*
 * The device messages: each string NUL-terminated and 0 after it; USB's
 * attributes 1 to 4 hex digits, lower case, its vendor and product not
 * both 0 (an id an AUTH can name), authorized 0 or 1; AUTH's id
 * not 0 and inside 32 bits, on 0 or 1.  0 if valid, -1 otherwise.
 */
int		bus_msg_validate_dev_usb(const struct bus_dev_usb *u);
int		bus_msg_validate_dev_gone(const struct bus_dev_gone *g);
int		bus_msg_validate_dev_auth(const struct bus_dev_auth *a);
/* INPUT: n within, each event of n one INPUT names, past n zeros.  0 or -1. */
int		bus_msg_validate_dev_input(const struct bus_dev_input *in);
/* LINK: carrier 0 or 1, mbps within, pad 0; all zeros with no MAC.  0 or -1. */
int		bus_msg_validate_dev_link(const struct bus_dev_link *l);
/* Whether an event is one an INPUT names (its sender's check too).  1 or 0. */
int		bus_msg_dev_event_ok(uint16_t type, uint16_t code, int32_t value);

/*
 * Validate a buffer range (buf_offset + buf_len) against a shared
 * memory region size.  Checks for overflow and bounds.
 * Returns 0 if valid, -1 otherwise.
 */
int		bus_msg_validate_buf_range(uint64_t buf_offset,
		    uint64_t buf_len, uint64_t region_size);

/*
 * A FRAME_DAMAGE against the shared region it names, region_size bytes:
 * its size each way 1..BUS_SURFACE_MAX_DIM, its stride a whole row of
 * pixels and at most BUS_SURFACE_MAX_DIM's, its offset a pixel's
 * multiple, and the frame, offset to offset + stride * height, inside
 * the region.  0 if valid, -1 otherwise.
 */
int		bus_msg_validate_frame_damage(
		    const struct bus_frame_damage *fd, uint64_t region_size);

#endif /* _BUS_MSG_H_ */
