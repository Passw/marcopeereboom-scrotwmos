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

#ifndef REGRESS_VMSW_RE_H
#define REGRESS_VMSW_RE_H

#include <stddef.h>
#include <string.h>

/*
 * Every pattern test_vm_switch reads its logs with, extended regexes, in
 * one place, so test_e2elib proves each against a line the code prints
 * and a near miss: a pattern that matches nothing makes a negative row
 * pass for nothing.  A name ending _F is a format of one %s (a session,
 * the uplink's name, a pid); VMSW_F fills it.
 *
 * The addresses (net_tap_plan): tag 2 is 100.64.0.8/30, gateway .9,
 * client .10; tag 3 100.64.0.12/30, .13 and .14; tag 1 (the socket
 * run's) .5 and .6.
 */

/*
 * Who writes a line: dom0 (swm-wl, its compositor and monitor), the VMM
 * itself (swm-vmm's own stderr), or a guest, relayed over its serial
 * console with swm-vmm's "vmm <pid>| " prefix (vmm/vmm.h SERIAL_PREFIX_FMT).
 */
#define RE_DOM0		"^swm-wl: "
#define RE_VMM		"^swm-vmm: "
#define RE_GUEST	"^vmm [0-9]+\\| "
/*
 * A guest's PID 1 says a line under its tag, "guest-std " and, once
 * known, its session's name (bin/scrotwmd/guest.c guest_say); the net
 * agent's lines have none.  net_dhcp's are warnx(3), under the guest
 * program's name.
 */
#define RE_GSAY		RE_GUEST "(guest-std ([^ ]+ )?)?"
#define RE_GWARN	RE_GUEST "[^ ]+: "

#define RE_WAYLAND	RE_DOM0 "Running on Wayland display [^ ]+$"
#define RE_DEVRUN	RE_DOM0 "time: a dev run: records judged and " \
			"logged, none applied$"
#define RE_LAUNCHED_F	RE_DOM0 "session %s: launched \\(pid [0-9]+, bus fd"
#define RE_LAUNCHFAIL_F	RE_DOM0 "session %s: launch failed"
#define RE_PORT_SW1	RE_DOM0 "session vmsw1: net port tag 2, guest " \
			"100\\.64\\.0\\.10$"
#define RE_PORT_SW2	RE_DOM0 "session vmsw2: net port tag 3, guest " \
			"100\\.64\\.0\\.14$"
#define RE_PORT_SW1_ANY	RE_DOM0 "session vmsw1: net port tag"
#define RE_PORT_NONE	RE_DOM0 "session vmnone: net port"
#define RE_STARTED	RE_DOM0 "trunk: started \\(pid [0-9]+\\)"
#define RE_READY	RE_DOM0 "trunk: ready, generation [0-9]+"
#define RE_UP2		RE_GSAY "net: eth0\\.2 up$"
#define RE_UP3		RE_GSAY "net: eth0\\.3 up$"
#define RE_DOWN2	RE_GSAY "net: eth0\\.2 down$"
#define RE_DOWN3	RE_GSAY "net: eth0\\.3 down$"
#define RE_IPADDR1	RE_GUEST ".*ipaddr=100\\.64\\.0\\.10,"
#define RE_IPADDR2	RE_GUEST ".*ipaddr=100\\.64\\.0\\.14,"
#define RE_LEASE	RE_GWARN "net: dhcp: .* 10\\.9\\.0\\.50/24, " \
			"router 10\\.9\\.0\\.1,"
#define RE_LEASE_ANY	RE_GWARN "net: dhcp: .* 10\\.9\\.0\\.50/24"
#define RE_MAC1		RE_VMM "net: mac 02:00:64:40:00:0a$"
#define RE_MAC2		RE_VMM "net: mac 02:00:64:40:00:0e$"
#define RE_MACT		RE_VMM "net: mac 02:00:00:00:00:01$"
#define RE_CMDLINE	RE_VMM "cmdline: "
#define RE_CMD_TRUNK	RE_VMM "cmdline: .*swm_net=trunk( |$)"
#define RE_CMD_ROLE	RE_VMM "cmdline: .*swm_net="
#define RE_CMD_DNS	" swm_dns=10\\.9\\.0\\.54( |$)"
#define RE_CMD_NTP	" swm_ntp=10\\.9\\.0\\.124( |$)"
#define RE_NETNS_F	RE_DOM0 "monitor: uplink %s, in a netns of its own$"
#define RE_DNS_NET	RE_GSAY "net: dns: clients to 10\\.9\\.0\\.54 " \
			"\\(net_dns\\)"
#define RE_RESOLV1	RE_GUEST ".*resolv: 100\\.64\\.0\\.9: bound"
#define RE_RESOLV2	RE_GUEST ".*resolv: 100\\.64\\.0\\.13: made"
#define RE_MEMORY	RE_GSAY "net: memory available [0-9]+ kB"
#define RE_NTP_NET	RE_GSAY "net: ntp: swm-ntp on 10\\.9\\.0\\.124 " \
			"\\(net_ntp\\)"
#define RE_NTP_LEASE	RE_GSAY "net: ntp: swm-ntp on 10\\.9\\.0\\.123 " \
			"\\(the lease\\)"
#define RE_STEP_DEV	RE_DOM0 "time: step of [0-9]+ ns taken; a dev run " \
			"applies none"
#define RE_STEP_TAKEN	RE_DOM0 "time: step of .* taken"
#define RE_STEP_REFUSED	RE_DOM0 "time: step of .* refused"
#define RE_OFF_CLAMP	RE_DOM0 "time: offset of 18[0-9]{10} ns taken as " \
			"[0-9]+, its budget"
#define RE_OFF_WHOLE	RE_DOM0 "time: offset of .* ns taken; a dev run"
#define RE_REFUSED	RE_GWARN "net: dhcp: .*refused a lease from the engine"
#define RE_NTP_NONE	RE_GSAY "net: ntp: no servers"
#define RE_ENGINE_EXIT	RE_GWARN "net: dhcp: .*engine exited"
#define RE_HELD1	RE_DOM0 "trunk: tag 1 held until"
#define RE_HELD2	RE_DOM0 "trunk: tag 2 held until"
#define RE_HELD3	RE_DOM0 "trunk: tag 3 held until"
#define RE_DROPPED2	RE_DOM0 "trunk: tag 2 dropped by the net VM"
#define RE_DROPPED3	RE_DOM0 "trunk: tag 3 dropped by the net VM"
#define RE_FLUSH3	RE_GSAY "net: tag 3: its conntrack flushed"
#define RE_KILLED9	RE_DOM0 "trunk: killed by signal 9$"
#define RE_AGENT_DROP	RE_GSAY "net: a .* from the compositor dropped"
#define RE_NOREPLY_F	RE_DOM0 "trunk: pid %s had no reply through the " \
			"compositor"
#define RE_NOREPLY_ANY_F RE_DOM0 "trunk: pid %s had no reply"
#define RE_TRUNK_END	RE_DOM0 "trunk: (exited|killed)"
#define RE_SOCKLOG	"(trunk|is a socket|launch)"
/* The alerts, raised or merged into one held. */
#define RE_A_KILLED	RE_DOM0 "alert #05020002\\.[0-9A-F]{8} .*\\) " \
			"(raised|merged)$"
#define RE_A_KILL	RE_DOM0 "alert #05030001\\.[0-9A-F]{8} .*\\) " \
			"(raised|merged)$"
#define RE_A_GONE	RE_DOM0 "alert #05050001\\.[0-9A-F]{8} .*\\) " \
			"(raised|merged)$"
#define RE_A_REFUSED	RE_DOM0 "alert #05050002\\.[0-9A-F]{8} .*\\) " \
			"(raised|merged)$"
/* The uplink. */
#define RE_CARRIER_F	RE_DOM0 "monitor: uplink %s carrier (up|down|unread) " \
			"\\([0-9]+ changes\\)$"
#define RE_CDOWN_F	RE_DOM0 "monitor: uplink %s carrier down " \
			"\\([0-9]+ changes\\)$"
#define RE_CUP_F	RE_DOM0 "monitor: uplink %s carrier up " \
			"\\([0-9]+ changes\\)$"
#define RE_UP_AGAIN	RE_GSAY "net: uplink carrier up again " \
			"\\([0-9]+, count [0-9]+\\)$"
#define RE_HOLDS	RE_GWARN "net: dhcp: [^ ]+: the lease holds$"
#define RE_GONE_F	RE_DOM0 "monitor: uplink %s is gone; the net VM " \
			"keeps its lease, with no carrier$"
#define RE_TAKEN_F	RE_DOM0 "monitor: uplink %s taken again, as [^ ]+$"
#define RE_OTHER_F	RE_DOM0 "monitor: uplink %s: another NIC holds its " \
			"name \\([^,]+, 52:54:00:3a:00:02\\); not taken$"
/* The probes' lines, and what each field must read. */
#define RE_PROBE_F	RE_GUEST "\\[compositor %s\\] .*swmprobe nat=[RT]"
#define RE_PROBE2_F	RE_GUEST "\\[compositor %s\\] .*swmprob2 nat=[RT]"
#define RE_PROBE0_F	RE_GUEST "\\[compositor %s\\] .*swmprob0 gw=[RT]"
#define RE_PROBE3_F	RE_GUEST "\\[compositor %s\\] .*swmprob3 nat=[RT]"
#define RE_RTT_F	RE_GUEST "\\[compositor %s\\] .*swmrtt [0-9]"
#define RE_BULK_F	RE_GUEST "\\[compositor %s\\] .*swmbulk [0-9]"
#define RE_DNS_F	RE_GUEST "\\[compositor %s\\] .*swmdns [0-9]"
#define RE_F_NAT	"nat=R "
#define RE_F_NAT3	"nat=R$"
#define RE_F_GWS	"gw=T124 .*wh=T124 "
#define RE_F_X		"x=T124 "
#define RE_F_LAN	"lan=T124$"
#define RE_F_GWX	"gw=T124 x=T124$"
#define RE_F_BULK	"swmbulk 8388608$"
#define RE_F_DNS1	"swmdns 198\\.51\\.100\\.1 nameserver 100\\.64\\.0\\.9$"
#define RE_F_DNS2	"swmdns 198\\.51\\.100\\.1 nameserver " \
			"100\\.64\\.0\\.13$"
#define RE_F_PROBE0	"gw=R nat=T124$"
/* A container on the switch (stage 5; runs 4 and 5). */
#define RE_CT_SWITCH_F	RE_DOM0 "session %s: guest, on the switch: the net VM " \
			"routes it$"
#define RE_CT_NONE_F	RE_DOM0 "session %s: guest, but no net VM routes it: " \
			"no network$"
#define RE_PORT_F	RE_DOM0 "session %s: net port tag [0-9]+, guest "
/*
 * A container's program says its line through its scrotwmd's log
 * (swm_wlr_log, bin/swm-wl/wl_log.c), not a guest's relay: a VM's line
 * begins "[compositor ", never with the program's name.
 */
#define RE_PROBEC	"^scrotwmd: \\[INFO\\] \\[main\\.c:[0-9]+\\] \\[.* " \
			"swmprobc nat=[RT]"
#define RE_PROBEI	"^scrotwmd: \\[INFO\\] \\[main\\.c:[0-9]+\\] \\[.* " \
			"swmprobi id=[0-9]+ "
#define RE_PROBE4_F	RE_GUEST "\\[compositor %s\\] .*swmprob4 nat=[RT]"
#define RE_F_CT		"nat=R gw=T124 x=T124 lan=T124$"
#define RE_F_CTNONE	"nat=T1 "
#define RE_F_P4		"nat=R ct=T124$"
#define RE_HELD_F	RE_DOM0 "trunk: tag %s held until"
#define RE_DROPPED_F	RE_DOM0 "trunk: tag %s dropped by the net VM"
#define RE_UP_F		RE_GSAY "net: eth0\\.%s up$"
#define RE_DOWN_F	RE_GSAY "net: eth0\\.%s down$"
#define RE_FLUSH_F	RE_GSAY "net: tag %s: its conntrack flushed"
/* The servers' logs. */
#define RE_SRV_UP	"^dhcp_serve: up on "
#define RE_SRV_REBOOT	"^dhcp_serve: seen [0-9]+ REQUEST reboot xid "
#define RE_BULK_SENT	"^bulk_serve: 10\\.9\\.0\\.50 sent 8388608$"
#define RE_BULK_ACC	"^bulk_serve: accepted [0-9]+$"
#define RE_BULK_HALF	"^bulk_serve: half [0-9]+$"
#define RE_BULK_CLOSED	"^bulk_serve: closed [0-9]+$"
#define RE_DNS_SEEN	"^dns_serve: 10\\.9\\.0\\.50 type 1$"
#define RE_NTP_ASKED	"^ntp_serve: .* answered$"
#define RE_NTP_ON	"^ntp_serve: on 10\\.9\\.0\\.123:123,"
#define RE_NTP_ANY	"answered"

/*
 * fmt with its one %s made arg, into buf: no printf, so a format need
 * not be a literal.  0, or -1 when it does not fit.
 */
static inline int
vmsw_fill(char *buf, size_t len, const char *fmt, const char *arg)
{
	const char	*s = strstr(fmt, "%s");
	size_t		 n, a;

	if (s == NULL || arg == NULL)
		return (strlcpy(buf, fmt, len) < len ? 0 : -1);
	n = (size_t)(s - fmt);
	a = strlen(arg);
	if (n + a + strlen(s + 2) + 1 > len)
		return (-1);
	memcpy(buf, fmt, n);
	memcpy(buf + n, arg, a);
	(void)strlcpy(buf + n + a, s + 2, len - n - a);
	return (0);
}

#ifdef VMSW_RE_TABLE
struct vmsw_re {
	const char	*re;
	const char	*arg;		/* a format's one %s; NULL: none */
	const char	*hit;
	const char	*miss;
};

static const struct vmsw_re	vmsw_res[] = {
	{ RE_WAYLAND, NULL, "swm-wl: Running on Wayland display wayland-1",
	    "swm-wl: Running on Wayland display " },
	{ RE_DEVRUN, NULL, "swm-wl: time: a dev run: records judged and "
	    "logged, none applied", "swm-wl: time: a dev run: records judged" },
	{ RE_LAUNCHED_F, "vmsw1", "swm-wl: session vmsw1: launched (pid 4242, "
	    "bus fd 9)",
	    "swm-wl: session vmsw2: launched (pid 4242, bus fd 9)" },
	{ RE_LAUNCHFAIL_F, "vmsw1", "swm-wl: session vmsw1: launch failed "
	    "\xe2\x80\x94 skipping; its workspace will refuse spawns",
	    "swm-wl: session vmsw1: launched (pid 1, bus fd 3)" },
	{ RE_PORT_SW1, NULL, "swm-wl: session vmsw1: net port tag 2, guest "
	    "100.64.0.10", "swm-wl: session vmsw1: net port tag 2, guest "
	    "100.64.0.100" },
	{ RE_PORT_SW2, NULL, "swm-wl: session vmsw2: net port tag 3, guest "
	    "100.64.0.14", "swm-wl: session vmsw2: net port tag 3, guest "
	    "100.64.0.1" },
	{ RE_PORT_SW1_ANY, NULL, "swm-wl: session vmsw1: net port tag 2, "
	    "guest 100.64.0.10", "swm-wl: session vmsw2: net port tag 3, "
	    "guest 100.64.0.14" },
	{ RE_PORT_NONE, NULL, "swm-wl: session vmnone: net port tag 1, guest "
	    "100.64.0.6",
	    "swm-wl: session vmnone: launched (pid 1, bus fd 3)" },
	{ RE_STARTED, NULL, "swm-wl: trunk: started (pid 4242) for 2 ports",
	    "swm-wl: trunk: the launch failed" },
	{ RE_READY, NULL, "swm-wl: trunk: ready, generation 1",
	    "swm-wl: trunk: ready" },
	{ RE_UP2, NULL, "vmm 7| guest-std net: eth0.2 up",
	    "vmm 7| guest-std net: eth0.3 up" },
	{ RE_UP3, NULL, "vmm 7| guest-std net: eth0.3 up",
	    "vmm 7| guest-std net: eth0.33 up" },
	{ RE_DOWN2, NULL, "vmm 7| guest-std net: eth0.2 down",
	    "vmm 7| guest-std net: eth0.2 up" },
	{ RE_DOWN3, NULL, "vmm 7| guest-std vmnet net: eth0.3 down",
	    "vmm 7| guest-std vmnet net: eth0x3 down" },
	{ RE_IPADDR1, NULL, "vmm 7|      device=eth0, hwaddr=02:00:64:40:00:0a,"
	    " ipaddr=100.64.0.10, mask=255.255.255.252",
	    "vmm 7|      device=eth0, ipaddr=100.64.0.100, " \
	    "mask=255.255.255.252" },
	{ RE_IPADDR2, NULL, "vmm 7|      device=eth0, ipaddr=100.64.0.14, "
	    "mask=x",
	    "vmm 7|      device=eth0, ipaddr=100.64.0.140, mask=x" },
	{ RE_LEASE, NULL, "vmm 7| scrotwmd: net: dhcp: eth0 10.9.0.50/24, "
	    "router 10.9.0.1, 2 name servers",
	    "vmm 7| scrotwmd: net: dhcp: eth0 10.9.0.50/24, router 10.9.0.10, "
	    "2 name servers" },
	{ RE_LEASE_ANY, NULL, "vmm 7| scrotwmd: net: dhcp: eth0 10.9.0.50/24, "
	    "router 10.9.0.1, 2 name servers",
	    "vmm 7| scrotwmd: net: dhcp: eth0 10.9.0.51/24, router 10.9.0.1, "
	    "2 name servers" },
	{ RE_MAC1, NULL, "swm-vmm: net: mac 02:00:64:40:00:0a",
	    "swm-vmm: net: mac 02:00:64:40:00:0a0" },
	{ RE_MAC2, NULL, "swm-vmm: net: mac 02:00:64:40:00:0e",
	    "swm-vmm: net: mac 02:00:64:40:00:0a" },
	{ RE_MACT, NULL, "swm-vmm: net: mac 02:00:00:00:00:01",
	    "swm-vmm: net: uplink: mac 52:54:00:3a:00:01" },
	{ RE_CMDLINE, NULL, "swm-vmm: cmdline: console=hvc0",
	    "swm-vmm: the cmdline" },
	{ RE_CMD_TRUNK, NULL, "swm-vmm: cmdline: console=hvc0 swm_net=trunk "
	    "swm_dns=10.9.0.54", "swm-vmm: cmdline: console=hvc0 "
	    "swm_net=trunked" },
	{ RE_CMD_ROLE, NULL, "swm-vmm: cmdline: console=hvc0 swm_net=trunk",
	    "swm-vmm: cmdline: console=hvc0 ip=100.64.0.10" },
	{ RE_CMD_DNS, NULL, "swm-vmm: cmdline: swm_net=trunk swm_dns=10.9.0.54",
	    "swm-vmm: cmdline: swm_net=trunk swm_dns=10.9.0.541" },
	{ RE_CMD_NTP, NULL, "swm-vmm: cmdline: swm_ntp=10.9.0.124 swm_dns=x",
	    "swm-vmm: cmdline: swm_ntp=10.9.0.1245" },
	{ RE_NETNS_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a, in a "
	    "netns of its own", "swm-wl: monitor: uplink swmu4242a is gone; "
	    "the net VM keeps its lease, with no carrier" },
	{ RE_DNS_NET, NULL, "vmm 7| guest-std net: dns: clients to 10.9.0.54 "
	    "(net_dns)",
	    "vmm 7| guest-std net: dns: clients to 10.9.0.53 (the lease)" },
	{ RE_RESOLV1, NULL, "vmm 7| [compositor vmsw1] resolv: 100.64.0.9: "
	    "bound",
	    "vmm 7| [compositor vmsw1] resolv: 100.64.0.99: bound" },
	{ RE_RESOLV2, NULL, "vmm 7| [compositor vmsw2] resolv: 100.64.0.13: "
	    "made",
	    "vmm 7| [compositor vmsw2] resolv: 100.64.0.13: bound" },
	{ RE_MEMORY, NULL, "vmm 7| guest-std net: memory available 400000 kB; "
	    "conntrack max 57344, buckets 16384, time_wait 30",
	    "vmm 7| guest-std net: memory available unknown" },
	{ RE_NTP_NET, NULL, "vmm 7| guest-std net: ntp: swm-ntp on 10.9.0.124 "
	    "(net_ntp)",
	    "vmm 7| guest-std net: ntp: swm-ntp on 10.9.0.123 (the lease)" },
	{ RE_STEP_DEV, NULL, "swm-wl: time: step of 181000000000 ns taken; a "
	    "dev run applies none", "swm-wl: time: step of 181000000000 ns "
	    "refused, too big (1 refused)" },
	{ RE_STEP_TAKEN, NULL, "swm-wl: time: step of 181000000000 ns taken; "
	    "a dev run applies none", "swm-wl: time: offset of 1 ns taken; a "
	    "dev run applies none" },
	{ RE_STEP_REFUSED, NULL, "swm-wl: time: step of 5 ns refused, x (1 "
	    "refused)", "swm-wl: time: step of 5 ns taken; a dev run applies "
	    "none" },
	{ RE_OFF_CLAMP, NULL, "swm-wl: time: offset of 181000000000 ns taken "
	    "as 500000000, its budget; a dev run applies none",
	    "swm-wl: time: offset of 18100000000 ns taken as 500000000, its "
	    "budget; a dev run applies none" },
	{ RE_OFF_WHOLE, NULL, "swm-wl: time: offset of 5 ns taken; a dev run "
	    "applies none", "swm-wl: time: offset of 5 ns taken as 4, its "
	    "budget; a dev run applies none" },
	{ RE_REFUSED, NULL, "vmm 7| scrotwmd: net: dhcp: eth0: refused a lease "
	    "from the engine",
	    "vmm 7| scrotwmd: net: dhcp: eth0: apply the lease" },
	{ RE_NTP_NONE, NULL, "vmm 7| guest-std net: ntp: no servers",
	    "vmm 7| guest-std net: ntp: swm-ntp on 10.9.0.124 (net_ntp)" },
	{ RE_ENGINE_EXIT, NULL, "vmm 7| scrotwmd: net: dhcp: eth0: engine "
	    "exited 1: no server",
	    "vmm 7| scrotwmd: net: dhcp: eth0: engine killed by signal 9" },
	{ RE_HELD1, NULL, "swm-wl: trunk: tag 1 held until the net VM drops "
	    "it", "swm-wl: trunk: tag 11 held until the net VM drops it" },
	{ RE_HELD2, NULL, "swm-wl: trunk: tag 2 held until the net VM drops "
	    "it", "swm-wl: trunk: tag 2 dropped by the net VM; control DEL" },
	{ RE_HELD3, NULL, "swm-wl: trunk: tag 3 held until the net VM drops "
	    "it", "swm-wl: trunk: tag 2 held until the net VM drops it" },
	{ RE_DROPPED2, NULL, "swm-wl: trunk: tag 2 dropped by the net VM; "
	    "control DEL", "swm-wl: trunk: tag 2 held until the net VM drops "
	    "it" },
	{ RE_DROPPED3, NULL, "swm-wl: trunk: tag 3 dropped by the net VM; "
	    "control DEL", "swm-wl: trunk: tag 2 dropped by the net VM; "
	    "control DEL" },
	{ RE_FLUSH3, NULL, "vmm 7| guest-std net: tag 3: its conntrack flushed",
	    "vmm 7| guest-std net: tag 2: its conntrack flushed" },
	{ RE_KILLED9, NULL, "swm-wl: trunk: killed by signal 9",
	    "swm-wl: trunk: killed by signal 15" },
	{ RE_AGENT_DROP, NULL, "vmm 7| net: a KEY from the compositor dropped",
	    "vmm 7| net: eth0.2 dropped" },
	{ RE_NOREPLY_F, "4242", "swm-wl: trunk: pid 4242 had no reply through "
	    "the compositor within the relay's deadline, killing it",
	    "swm-wl: trunk: pid 42421 had no reply through the compositor "
	    "within the relay's deadline, killing it" },
	{ RE_NOREPLY_ANY_F, "4242", "swm-wl: trunk: pid 4242 had no reply "
	    "through the compositor within the relay's deadline, killing it",
	    "swm-wl: trunk: pid 4243 had no reply through the compositor "
	    "within the relay's deadline, killing it" },
	{ RE_TRUNK_END, NULL, "swm-wl: trunk: exited 1",
	    "swm-wl: trunk: started (pid 1) for 1 ports" },
	{ RE_SOCKLOG, NULL, "swm-wl: trunk: started (pid 1) for 1 ports",
	    "swm-wl: session vmsw1: net port tag 1" },
	{ RE_A_KILLED, NULL, "swm-wl: alert #05020002.FFFFFFFF .: the net VM "
	    "was killed (1) raised", "swm-wl: alert #05020002.FFFFFFFF .: the "
	    "net VM was killed (1) dismissed" },
	{ RE_A_KILL, NULL, "swm-wl: alert #05030001.FFFFFFFF .: x (2) merged",
	    "swm-wl: alert #05030002.FFFFFFFF .: x (2) merged" },
	{ RE_A_GONE, NULL, "swm-wl: alert #05050001.FFFFFFFF .: the uplink is "
	    "gone (1) raised", "swm-wl: alert #05050002.FFFFFFFF .: another "
	    "NIC (1) raised" },
	{ RE_A_REFUSED, NULL, "swm-wl: alert #05050002.FFFFFFFF .: x (1) "
	    "raised", "swm-wl: alert #05050001.FFFFFFFF .: x (1) raised" },
	{ RE_CARRIER_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a "
	    "carrier up (0 changes)", "swm-wl: monitor: uplink swmu4242b "
	    "carrier up (0 changes)" },
	{ RE_CDOWN_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a carrier "
	    "down (1 changes)", "swm-wl: monitor: uplink swmu4242a carrier up "
	    "(2 changes)" },
	{ RE_CUP_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a carrier up "
	    "(2 changes)", "swm-wl: monitor: uplink swmu4242a carrier down "
	    "(1 changes)" },
	{ RE_UP_AGAIN, NULL, "vmm 7| guest-std net: uplink carrier up again "
	    "(1, count 2)",
	    "vmm 7| guest-std net: uplink carrier up" },
	{ RE_HOLDS, NULL, "vmm 7| scrotwmd: net: dhcp: eth1: the lease holds",
	    "vmm 7| scrotwmd: net: dhcp: eth1: the lease holds not" },
	{ RE_GONE_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a is gone; "
	    "the net VM keeps its lease, with no carrier", "swm-wl: monitor: "
	    "uplink swmu4242a is not there; not taken" },
	{ RE_TAKEN_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a taken "
	    "again, as swmu4242c", "swm-wl: monitor: uplink swmu4242a back as "
	    "swmu4242c, not taken: renamed" },
	{ RE_OTHER_F, "swmu4242a", "swm-wl: monitor: uplink swmu4242a: another "
	    "NIC holds its name (swmu4242a, 52:54:00:3a:00:02); not taken",
	    "swm-wl: monitor: uplink swmu4242a: another NIC holds its name "
	    "(swmu4242a, 52:54:00:3a:00:01); not taken" },
	{ RE_PROBE_F, "vmsw1", "vmm 7| [compositor vmsw1] swmprobe nat=R "
	    "gw=T124 x=T124 wh=T124 lan=T124",
	    "vmm 7| [compositor vmsw2] swmprobe nat=R" },
	{ RE_PROBE2_F, "vmsw2", "vmm 7| [compositor vmsw2] swmprob2 nat=R "
	    "gw=T124 x=T124",
	    "vmm 7| [compositor vmsw2] swmprobe nat=R" },
	{ RE_PROBE0_F, "vmsw1", "vmm 7| [compositor vmsw1] swmprob0 gw=R "
	    "nat=T124",
	    "vmm 7| [compositor vmsw1] swmprob0 gw=" },
	{ RE_PROBE3_F, "vmsw1", "vmm 7| [compositor vmsw1] swmprob3 nat=R",
	    "vmm 7| [compositor vmsw1] swmprobe nat=R" },
	{ RE_F_NAT3, NULL, "swmprob3 nat=R", "swmprob3 nat=RR" },
	{ RE_RTT_F, "vmsw1", "vmm 7| [compositor vmsw1] swmrtt 90 120 400 900",
	    "vmm 7| [compositor vmsw1] swmrtt " },
	{ RE_BULK_F, "vmsw1", "vmm 7| [compositor vmsw1] swmbulk 8388608",
	    "vmm 7| [compositor vmsw3] swmbulk 8388608" },
	{ RE_DNS_F, "vmsw2", "vmm 7| [compositor vmsw2] swmdns 198.51.100.1 "
	    "nameserver 100.64.0.13", "vmm 7| [compositor vmsw2] swmdns " },
	{ RE_F_NAT, NULL, "swmprobe nat=R gw=T124", "swmprobe nat=T124 gw=R" },
	{ RE_F_GWS, NULL, "nat=R gw=T124 x=T124 wh=T124 lan=T124",
	    "nat=R gw=T124 x=T124 wh=R lan=T124" },
	{ RE_F_X, NULL, "nat=R gw=T124 x=T124 wh=T124", "nat=R gw=T124 x=R "
	    "wh=T124" },
	{ RE_F_LAN, NULL, "wh=T124 lan=T124", "wh=T124 lan=T1244" },
	{ RE_F_GWX, NULL, "swmprob2 nat=R gw=T124 x=T124", "swmprob2 nat=R "
	    "gw=T124 x=T1" },
	{ RE_F_BULK, NULL, "[compositor vmsw1] swmbulk 8388608",
	    "[compositor vmsw1] swmbulk 83886080" },
	{ RE_F_DNS1, NULL, "swmdns 198.51.100.1 nameserver 100.64.0.9",
	    "swmdns 198.51.100.1 nameserver 100.64.0.99" },
	{ RE_F_DNS2, NULL, "swmdns 198.51.100.1 nameserver 100.64.0.13",
	    "swmdns 198.51.100.1 nameserver 100.64.0.9" },
	{ RE_F_PROBE0, NULL, "swmprob0 gw=R nat=T124", "swmprob0 gw=R nat=R" },
	{ RE_CT_SWITCH_F, "ctsw", "swm-wl: session ctsw: guest, on the switch: "
	    "the net VM routes it", "swm-wl: session ctsw: guest, but no net VM "
	    "routes it: no network" },
	{ RE_CT_NONE_F, "ctsw", "swm-wl: session ctsw: guest, but no net VM "
	    "routes it: no network", "swm-wl: session ctsw: guest, as uid 0: no "
	    "network" },
	{ RE_PORT_F, "ctsw", "swm-wl: session ctsw: net port tag 2, guest "
	    "100.64.0.10", "swm-wl: session ctswx: net port tag 2, guest "
	    "100.64.0.10" },
	{ RE_PROBEC, NULL, "scrotwmd: [INFO] [main.c:1740] ['bash' '-c' "
	    "'r(){ m=$(timeout:24] swmprobc nat=R gw=T124 x=T124 lan=T124",
	    "[compositor vmsw1] scrotwmd: [INFO] [main.c:1740] ['bash':7] "
	    "swmprobc nat=R gw=T124 x=T124 lan=T124" },
	{ RE_PROBEI, NULL, "scrotwmd: [INFO] [main.c:1740] ['bash' '-c' "
	    "'set --:42] swmprobi id=500004 cap=0000000000000000",
	    "scrotwmd: [INFO] [main.c:1740] ['bash' '-c' 'set --:42] swmprobi "
	    "id= cap=0000000000000000" },
	{ RE_PROBE4_F, "vmsw1", "vmm 7| [compositor vmsw1] swmprob4 nat=R "
	    "ct=T124",
	    "vmm 7| [compositor vmsw1] swmprobe nat=R ct=T124" },
	{ RE_F_CT, NULL, "swmprobc nat=R gw=T124 x=T124 lan=T124",
	    "swmprobc nat=R gw=T124 x=T124 lan=R" },
	{ RE_F_CTNONE, NULL, "swmprobc nat=T1 gw=T1", "swmprobc nat=T124 "
	    "gw=T124" },
	{ RE_F_P4, NULL, "swmprob4 nat=R ct=T124", "swmprob4 nat=R ct=R" },
	{ RE_HELD_F, "2", "swm-wl: trunk: tag 2 held until the net VM drops "
	    "it", "swm-wl: trunk: tag 22 held until the net VM drops it" },
	{ RE_DROPPED_F, "2", "swm-wl: trunk: tag 2 dropped by the net VM; "
	    "control DEL", "swm-wl: trunk: tag 3 dropped by the net VM; "
	    "control DEL" },
	{ RE_UP_F, "2", "vmm 7| guest-std net: eth0.2 up",
	    "vmm 7| guest-std net: eth0.22 up" },
	{ RE_DOWN_F, "2", "vmm 7| guest-std net: eth0.2 down",
	    "vmm 7| guest-std net: eth0.2 up" },
	{ RE_FLUSH_F, "2", "vmm 7| guest-std net: tag 2: its conntrack flushed",
	    "vmm 7| guest-std net: tag 20: its conntrack flushed" },
	{ RE_SRV_UP, NULL, "dhcp_serve: up on swmu4242b, mode ok",
	    "dhcp_serve: seen 5 DISCOVER xid 00000001" },
	{ RE_SRV_REBOOT, NULL, "dhcp_serve: seen 5123 REQUEST reboot xid "
	    "0000abcd ciaddr 0.0.0.0 req 10.9.0.50 sid 0.0.0.0",
	    "dhcp_serve: seen 5123 REQUEST select xid 0000abcd ciaddr 0.0.0.0 "
	    "req 10.9.0.50 sid 10.9.0.1" },
	{ RE_BULK_SENT, NULL, "bulk_serve: 10.9.0.50 sent 8388608",
	    "bulk_serve: 10.9.0.50 sent 838860" },
	{ RE_BULK_ACC, NULL, "bulk_serve: accepted 5123", "bulk_serve: up on "
	    "198.51.100.1:7000" },
	{ RE_BULK_HALF, NULL, "bulk_serve: half 5200", "bulk_serve: accepted "
	    "5123" },
	{ RE_BULK_CLOSED, NULL, "bulk_serve: closed 9000", "bulk_serve: "
	    "10.9.0.50 sent 8388608" },
	{ RE_DNS_SEEN, NULL, "dns_serve: 10.9.0.50 type 1",
	    "dns_serve: 10.9.0.50 type 28" },
	{ RE_NTP_ASKED, NULL, "ntp_serve: 10.9.0.50 answered",
	    "ntp_serve: on 10.9.0.124:123, offset +181.000 s" },
	{ RE_NTP_ON, NULL, "ntp_serve: on 10.9.0.123:123, offset +3600.000 s",
	    "ntp_serve: on 10.9.0.124:123, offset +181.000 s" },
	{ RE_NTP_ANY, NULL, "ntp_serve: 10.9.0.50 answered",
	    "ntp_serve: on 10.9.0.123:123, offset +3600.000 s" },
	{ NULL, NULL, NULL, NULL }
};
#endif /* VMSW_RE_TABLE */

#endif /* REGRESS_VMSW_RE_H */
