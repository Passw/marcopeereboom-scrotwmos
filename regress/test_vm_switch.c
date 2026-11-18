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
 * test_vm_switch -- the switch, live, end to end: real sessions in a real
 * config under the root monitor.  A VM with no NIC first, then two VMs on
 * the switch (the second nat, which takes it when the net VM routes:
 * stage 5); the monitor starts the net VM's trunk -- swm-vmm -T on the netvm
 * kernel -- once a switch port is live, sends it each port, and hands the
 * compositor the trunk's bus, which relays the port plan: the trunk's
 * agent brings a port's VLAN up on its ADD, with the tag's gateway, and
 * none at boot.  The suite runs in L1 (test_vm_switch_boot.sh), the dom0
 * PID 1 of its own namespaces (e2e_child init), its log the kernel's,
 * after the stub's handoff and the install's NIC records (dom0_lay).
 * The uplink (3a, devroute): the box's NIC, qemu's e1000e, which the dom0
 * holds and gives whole to the trunk through VFIO; on its QEMU hub, the
 * servers' NIC, in a netns of the test's, with a DHCP server and a host
 * past it; the net VM holds a lease.  The router: each client
 * reaches that host through the net VM's NAT, and nothing else -- no
 * gateway, no other client, no LAN -- and a LAN host reaches neither
 * gateway nor client through the lease.  The
 * resolver: a client's is its gateway, and the net VM sends it on to
 * the config's net_dns, over the lease's dead one.  The time: the net
 * VM's ntpd asks the config's net_ntp, never the lease's server, and dom0
 * hears the step it took.  A released port's DEL goes to the agent, which
 * has PID 1 flush the tag's conntrack and whose DROPPED frees the slot.
 * The trunk killed, the monitor starts another and the plan is replayed;
 * stopped, the relay's deadline kills it and frees what it held; the
 * monitor gone, so is the trunk.  The server hands out a bad lease, which
 * PID 1 refuses, then none, then a good one.  Then the dom0 booted again:
 * the NIC whole to its trunk again, and the relay's deadline.  The
 * trunk's alerts.  Last, stage 4's own run: the uplink's carrier,
 * taken down and up by QEMU (set_link), under a flow that spans it, and
 * three flaps inside a minute.  Then stage 5's containers: a nat
 * container on the switch, its tap its port, beside a VM; then a nat
 * container alone, with no net VM, which gets no network.
 *
 * Read from the processes and the logs, never from counts.  A pid read
 * from a log is only a candidate (a guest writes that log too): it is
 * trusted by its role's parent, comm, uid and start, and signalled only
 * through a pidfd.  The probe is bash's /dev/tcp from the guest: R, a
 * connect refused (a RST from the host past the uplink, a round trip
 * through the NAT); T124, a connect timed out (the net VM's rules drop,
 * and send no ICMP).
 *
 * Its rows: the C port of test_vm_switch.sh's, the shell's line beside
 * each it kept, then 4a's, stage 4's and stage 5's containers'.  Row,
 * line, function, what is read:
 *
 *   1  :451  run1   the monitor's caps: no CAP_SYS_TIME, the test's init line
 *   2  :616  run1   the tags' lines; none for vmnone
 *   3  :626  run1   one "trunk: started", after the first port's line
 *   4  :646  run1   the trunk's ppid, comm, uids, argv
 *   5  :662  run1   READY, eth0.2 and .3 up, no other tag
 *   6  :678  run1   the first client's -N, its kernel's ipaddr=
 *   7  :687  run1   the second's
 *   8  :696  run1   each port's switch end: monitor and trunk alone
 *   9  :708  run1   the control pair; the trunk's five sockets
 *  10  :730  run1   the trunk's bus: trunk and compositor alone
 *  11  :743  run1   not dumpable, with its control
 *  12  :1730 run1   each VMM in an empty root of its own
 *  13-16 :762 run1  the probe: nat=R, gw/wh T124, x T124, lan T124
 *  17  :797  run1   the MACs
 *  18-19 :811 run1  the second's probe: nat=R, gw and x T124
 *  20  :845  run1   swm_net= on the trunk's cmdline alone
 *  21  :862  run1   the uplink, the box's NIC, given whole: -A, -V
 *  22  :869  run1   the lease
 *  23  :876  run1   the lease present with the link's MAC
 *  24  :882  run1   the trunk stopped, the lease silent
 *  25  :891  run1   8 MiB counted; its host saw the lease
 *  26  :905  run1   net_dns on the cmdline and used; resolv bound
 *  27  :914  run1   a client resolves through its gateway
 *  28  :926  run1   a linked resolv.conf
 *  29  :936  run1   a LAN host through the lease: T124 both
 *  30  :947  run1   the uplink's VFIO group held by none
 *  31  :955  run1   the conntrack table fits
 *  32  :988  run1   net_ntp asked
 *  33  :999  run1   one 181 s STEP taken, none refused
 *  34  :1011 run1   an OFFSET clamped, none taken whole
 *  35  :1029 run1   a bad lease refused
 *  36  :1049 run1   no server, then a lease
 *  37  :1064 run1   swm-ntp on net_ntp again
 *  38  :1074 run1   a released port's end held by none
 *  39  :1089 run1   held, then DROPPED
 *  40  :1104 run1   down, then flushed
 *  41  :1114 run1   the first client still reaches out
 *  42  :1125 run1   a new trunk takes the live port
 *  43  :1146 run1   the NIC whole to the new trunk, a lease again
 *  44  :1157 run1   after the restart: tag 2 alone
 *  45  :1168 run1   the new trunk's sockets
 *  46  :1188 run1   the client through the new trunk
 *  47  :1198 run1   the agent took the plan alone
 *  48  :1208 run1   the trunk stopped: the slot held
 *  49  :1226 run1   a DROPPED read late, before the deadline
 *  50  :1252 run1   the monitor gone, the trunk ended by it
 *  51  :1274 run2   the dom0 again: a trunk, the NIC whole, its port
 *  52  :1379 run2   the trunk stopped: the slot held
 *  53  :1388 run2   no DROPPED by the deadline: killed, said, freed
 *  54  :1402 run2   the lease's time server asked by no one
 *  55-56    rows4a  ALERT_NET_KILLED on run 1's kills; ALERT_NET_KILL on
 *                   run 2's deadline
 *  57-63    run3    stage 4c-2: the net VM's carrier edges, INIT-REBOOT,
 *                   a flow across the outage, three flaps
 *  64       run4    a nat container on the switch, as tag 2, said
 *  65       run4    the monitor's tap and the trunk's tun fd: one file
 *  66       run4    its probe: nat=R, gw, the VM, the LAN T124; witness
 *  67       run4    the VM's probe of the container: T124
 *  68       run4    its resolver its gateway, read-only; a name resolved
 *  69       run4    its uid, no caps, its own netns
 *  70       run4    a new trunk takes the tap; the container out again
 *  71       run4    its end: held, DROPPED, down, flushed; no tun fd left
 *  72       run4    no net_ntp: the lease's time server; dom0 one STEP
 *  73       run5    no net VM: said, no network
 *  74       run5    no port, no trunk, no swmc link
 *  75       run5    its probe fails at once
 *
 * A baseline the shell took as a count is here a byte offset taken at the
 * same point; a wait is for a match past it.
 *
 * The swm-wl and swm-vmm under test run from a tree staged as the
 * appliance ships it (stage), so the monitor's trunk and the clients run
 * the swm-vmm named, and the launcher verifies the kernels there.
 *
 * usage: test_vm_switch <swm-wl> <swm-vmm>, as root in L1 (make
 * check-vm-switch: test_vm_switch_boot.sh, vmsw_l1.sh).  The run's logs
 * and configs are kept in /scratch/vmsw.<date>.<pid>/, said on the first
 * and last line, and copied to build/regress by vmsw_l1.sh.
 */

#define _GNU_SOURCE	/* setns, unshare, pipe2 */

#include "lib/libkeys/keys.h"
#include "lib/libsession/gpu_rom.h"
#include "lib/libsession/net_nl.h"
#include "lib/libsession/vfio_place.h"	/* VFIO_SLOT */
#include "lib/libsession/session.h"

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <arpa/inet.h>
#include <linux/capability.h>
#include <linux/kcmp.h>
#include <linux/loop.h>
#include <linux/openat2.h>
#include <net/if.h>
#include <netinet/in.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "e2e.h"
#include "tally.h"
#include "vmsw_re.h"
#include "root_store.h"

#define PLAN		75
#define PLAN_RUN1	50		/* rows 1-50 */
#define PLAN_RUN2	4		/* rows 51-54 */
#define PLAN_S4		7		/* rows 57-63 */
#define PLAN_RUN4	9		/* rows 64-72 */
#define PLAN_RUN5	3		/* rows 73-75 */
#define PLAN_NICS	4		/* run6, NICS=3's run alone */

#define NO		"vmnone"
#define NO_UID		500002
#define SW		"vmsw1"
#define SW_UID		500001
#define SW2		"vmsw2"
#define SW2_UID		500003
#define CT		"ctsw"
#define CT_UID		500004
#define TRUNK_UID	499998		/* NET_TRUNK_UID, session_uid.h */
/*
 * The servers parse what the guests send: a uid of their own, no home,
 * no sudo -- never the operator's, who has it.
 */
#define SRV_UID		499990
#define CG_ROOT		"/sys/fs/cgroup/scrotwm"
#define VMSW_DIR	"/run/scrotwmos-vmsw"
#define VMSW_LOCK	VMSW_DIR "/lock"
#define VMSW_STATE	VMSW_DIR "/state"

#define A4(a, b, c, d)	((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | \
			    (uint32_t)(c) << 8 | (uint32_t)(d))
#define PLAN_ADDR(t, h)	(A4(100, 64, 0, 0) + (uint32_t)(t) * 4 + (h))
#define SRV_ADDR	A4(10, 9, 0, 1)
#define LEASE		A4(10, 9, 0, 50)
#define NET		A4(198, 51, 100, 1)	/* the host past the uplink */
#define RESOLVER	A4(10, 9, 0, 54)
#define NTPS		A4(10, 9, 0, 123)	/* the lease's, never asked */
#define NTPC		A4(10, 9, 0, 124)	/* net_ntp's */
#define CGNAT		A4(100, 64, 0, 0)
#define CGNAT_MASK	A4(255, 192, 0, 0)
#define BULK_BYTES	8388608L

static const uint8_t	upl_mac[6] = { 0x52, 0x54, 0x00, 0x3a, 0x00, 0x01 };
/* The servers' NIC's, test_vm_switch_boot.sh's. */
static const uint8_t	srv_mac[6] = { 0x52, 0x54, 0x00, 0x3a, 0x00, 0x02 };
/* QEMU's monitor's port in L1, by its name (test_vm_switch_boot.sh). */
#define QMP_PORT	"org.scrotwmos.qmp"

/*
 * The four programs of the first run, each bash -c '<body>' with no
 * single quote in its body (the config's argsep takes a single-quoted
 * span whole), each under BUS_SPAWN_CMD_MAX.  R_FN: R a refusal, T<code>
 * anything else; each probe's first answer is its positive (nat, a RST
 * through the NAT), so a T after it is the firewall, not the wire.
 */
#define R_FN		"r(){ m=$(timeout $2 bash -c " \
			"\"exec 3<>/dev/tcp/$1/9\" 2>&1);c=$?;" \
			"[[ $m == *refused ]]&&echo R||echo T$c;}"
#define PROBE_BODY	R_FN ";echo swmprobe nat=$(r 198.51.100.1 9) " \
			"gw=$(r 100.64.0.9 3) x=$(r 100.64.0.14 3) " \
			"wh=$(r 100.64.0.13 3) lan=$(r 10.9.0.1 3)"
#define PROBE2_BODY	R_FN ";echo swmprob2 nat=$(r 198.51.100.1 9) " \
			"gw=$(r 100.64.0.13 3) x=$(r 100.64.0.10 3)"
#define BULK_BODY	"exec 3<>/dev/tcp/198.51.100.1/7000;" \
			"echo swmbulk $(wc -c <&3)"
#define DNS_BODY	"getent ahostsv4 x.test|{ read a b;echo swmdns $a " \
			"$(head -1 /etc/resolv.conf);}"
#define RTT_BODY	"for i in {1..1000};do t=$EPOCHREALTIME;" \
			"{ : 3<>/dev/tcp/198.51.100.1/9;} 2>/dev/null;" \
			"echo $((${EPOCHREALTIME/./}-${t/./}));done|sort -n|" \
			"awk \"{a[NR]=\\$1;s+=\\$1}END{print \\\"swmrtt\\\"," \
			"a[1],int(s/NR),a[990],a[NR]}\""
/*
 * Stage 5's: a container's probe (tag 2: its gateway .9; the VM, tag 1,
 * at .6), what it is, and the VM's probe of the container.
 */
#define PROBEC_BODY	R_FN ";echo swmprobc nat=$(r 198.51.100.1 9) " \
			"gw=$(r 100.64.0.9 3) x=$(r 100.64.0.6 3) " \
			"lan=$(r 10.9.0.1 3)"
#define INFOC_BODY	"set -- $(getent ahostsv4 x.test);" \
			"f=$(readlink -f /etc/resolv.conf);echo swmprobi " \
			"id=$UID cap=$(grep CapEff /proc/$$/status|" \
			"cut -f2) ns=$(readlink /proc/$$/ns/net) " \
			"ro=$(grep -c \" $f ro[, ]\" /proc/$$/mountinfo) " \
			"rs=$(head -1 $f|tr \" \" _) dns=$1"
#define PROBE4_BODY	R_FN ";echo swmprob4 nat=$(r 198.51.100.1 9) " \
			"ct=$(r 100.64.0.10 3)"

struct srv {
	pid_t		 pid;
	int		 pfd;
	char		 path[PATH_MAX];
	struct e2e_log	 log;
};

struct run {
	char		 log_path[PATH_MAX];
	struct e2e_log	 log;
	pid_t		 wm;		/* what was spawned */
	int		 wmpfd;
	pid_t		 mon;		/* the monitor */
	pid_t		 kmsg;		/* its log's relay (kmsg_relay) */
	int		 kmsg_end;	/* the relay's pipe, -1 none */
	unsigned long long mon_start;
	char		 sock[128];
	size_t		 mark_kill;	/* before the kill 4a reads */
};

static struct {
	char		 root[1024];
	char		 wl_src[PATH_MAX];	/* the swm-wl under test */
	char		 vmm_src[PATH_MAX];	/* the swm-vmm under test */
	char		 tree[1100];		/* /scratch/tree.XXXXXX */
	char		 swm_wl[PATH_MAX];	/* the tree's */
	char		 vmm[PATH_MAX];		/* the tree's */
	char		 rootfs[1100];
	char		 blob[PATH_MAX];
	char		 netvm[PATH_MAX];
	char		 wtype[PATH_MAX];
	char		 dhcpd[PATH_MAX];
	char		 bulkd[PATH_MAX];
	char		 dnsd[PATH_MAX];
	char		 ntpd[PATH_MAX];
	struct e2e_op	 op;
	uid_t		 swm_uid;		/* _swm, the compositor's */
	uint8_t		 master[KEYS_MASTER_LEN];	/* the run's world's */
	char		 run[1200];		/* kept: logs and configs */
	char		 work[64];		/* /scratch: the runtime dir */
	char		 voldir[1200];
	char		 conf[PATH_MAX];
	char		 ups[IFNAMSIZ];
	int		 uns;			/* the servers' netns */
	int		 srvns;			/* where the servers' NIC is */
	int		 base;
	int		 nsrv;			/* srv logs so far */
	struct srv	 srv, bulk, dns, ntpp, ntpcp;
	struct run	 r1, r2, r3, r4, r5;
	struct run	*r;			/* the one running */
	int		 row;
} V;

/* For the record, one line a measure, at the end. */
static struct {
	char		what[96];
	long long	ms;
	long long	limit;
	int		res;			/* polled every res ms, or 0 */
}		timings[32];
static int	ntimings;

static void
timing(const char *what, long long ms, long long limit, int res)
{
	if (ntimings == (int)(sizeof(timings) / sizeof(timings[0])))
		return;
	(void)strlcpy(timings[ntimings].what, what,
	    sizeof(timings[ntimings].what));
	timings[ntimings].ms = ms;
	timings[ntimings].limit = limit;
	timings[ntimings].res = res;
	ntimings++;
	printf("    measured: %s %lld ms%s\n", what, ms,
	    res ? " (polled)" : "");
}

/* The run ends at once on a stop: its children follow by PDEATHSIG. */
static void
stop_check(void)
{
	if (e2e_stop_flag) {
		printf("FAIL: stopped by signal %d at row %d\n", e2e_stop_flag,
		    V.row);
		fflush(stdout);
		_exit(1);
	}
}

/*
 * A VMM's jail from outside, as root: its mount namespace not ours, its
 * root's names exactly "proc", and two mounts, the root and its proc.  1
 * jailed, 0 not, -1 unreadable.
 */
static int
vmm_jailed(pid_t pid)
{
	struct dirent	*de;
	DIR		*d;
	FILE		*f;
	char		 path[64], a[64], b[64], line[512];
	ssize_t		 n, m;
	int		 names = 0, onlyproc = 1, mounts = 0;

	(void)snprintf(path, sizeof(path), "/proc/%d/ns/mnt", (int)pid);
	n = readlink(path, a, sizeof(a) - 1);
	m = readlink("/proc/self/ns/mnt", b, sizeof(b) - 1);
	if (n <= 0 || m <= 0)
		return (-1);
	a[n] = b[m] = '\0';
	(void)snprintf(path, sizeof(path), "/proc/%d/root", (int)pid);
	if ((d = opendir(path)) == NULL)
		return (-1);
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		names++;
		if (strcmp(de->d_name, "proc") != 0)
			onlyproc = 0;
	}
	(void)closedir(d);
	(void)snprintf(path, sizeof(path), "/proc/%d/mountinfo", (int)pid);
	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		mounts++;
	(void)fclose(f);
	return (strcmp(a, b) != 0 && names == 1 && onlyproc && mounts == 2);
}

/* The next row: a marker in the running log, so a reader lines them up. */
static void
row(void)
{
	char	line[96];
	int	fd, n;

	stop_check();
	V.row++;
	if (V.r == NULL)
		return;
	n = snprintf(line, sizeof(line), "=== row %d mono %lld\n", V.row,
	    e2e_ms());
	if ((fd = open(V.r->log_path, O_WRONLY | O_APPEND | O_CLOEXEC |
	    O_NOFOLLOW)) != -1) {
		(void)!write(fd, line, (size_t)n);
		(void)close(fd);
	}
}

/* A format's one %s filled, for a pattern. */
static const char *
re_f(char *buf, size_t len, const char *fmt, const char *arg)
{
	if (vmsw_fill(buf, len, fmt, arg) != 0)
		abort();
	return (buf);
}

static struct e2e_log *
L(void)
{
	return (&V.r->log);
}

static size_t
mark(void)
{
	return (e2e_log_end(L()));
}

static int
count(const char *re, size_t since)
{
	return (e2e_log_count(L(), re, since));
}

static int
seen(const char *re, size_t since)
{
	return (e2e_log_find(L(), re, since) != -1);
}

/* A wait a stop ends: the run ends with it, and no row is judged on it. */
static long
wait_re(const char *re, size_t since, int ms)
{
	long	at = e2e_log_wait(L(), re, since, ms);

	stop_check();
	return (at);
}

/* The last line of re past since, or "". */
static void
last(const char *re, size_t since, char *buf, size_t len)
{
	(void)e2e_log_last(L(), re, since, buf, len);
}

static void
show(const char *re, size_t since, int n)
{
	e2e_log_show(L(), re, since, n);
}

/*
 * A file of the kept directory, made new, root's and readable: no uid
 * under test can swap a name there.  Its fd, or -1.
 */
static int
run_file(const char *path, int flags)
{
	return (open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
	    O_NOFOLLOW | flags, 0644));
}

/* A file copied to dst, made new, root's, at mode.  0, or -1. */
static int
copy_file(const char *src, const char *dst, mode_t mode)
{
	char	buf[65536];
	ssize_t	n;
	int	in, out, ok = 1;

	if ((in = open(src, O_RDONLY | O_CLOEXEC)) == -1)
		return (-1);
	if ((out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, mode)) == -1) {
		(void)close(in);
		return (-1);
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) {
			ok = 0;
			break;
		}
	if (n < 0 || fchmod(out, mode) != 0)
		ok = 0;
	(void)close(in);
	return (close(out) == 0 && ok ? 0 : -1);
}

/* A path under the run's kept directory. */
static void
run_path(char *buf, size_t len, const char *name)
{
	(void)snprintf(buf, len, "%s/%s", V.run, name);
}

/* The envp every child gets, built from nothing. */
static char	env_path[] =
    "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";

static void
op_env(char **envp, char bufs[][PATH_MAX + 32], const char *extra1,
    const char *extra2)
{
	int	n = 0;

	envp[n++] = env_path;
	(void)snprintf(bufs[0], PATH_MAX + 32, "HOME=%s", V.op.home);
	envp[n++] = bufs[0];
	if (extra1 != NULL)
		envp[n++] = (char *)extra1;
	if (extra2 != NULL)
		envp[n++] = (char *)extra2;
	envp[n] = NULL;
}

/*
 * A server in the servers' netns, dropped to the operator but for the
 * two caps its port and its device need; its output to log.
 */
static int
srv_spawn(struct srv *s, const char *logname, char *const argv[])
{
	struct e2e_child	c;
	char			*envp[8], bufs[1][PATH_MAX + 32];
	int			fd;

	memset(s, 0, sizeof(*s));
	s->pfd = -1;
	run_path(s->path, sizeof(s->path), logname);
	if ((fd = run_file(s->path, O_APPEND)) == -1)
		return (-1);
	op_env(envp, bufs, NULL, NULL);
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.envp = envp;
	c.netns = V.uns;
	c.drop = 1;
	c.uid = SRV_UID;
	c.gid = SRV_UID;
	c.keep = 1ULL << CAP_NET_RAW | 1ULL << CAP_NET_BIND_SERVICE;
	c.out = fd;
	c.in = -1;
	s->pid = e2e_spawn(&c, &s->pfd);
	(void)close(fd);
	(void)e2e_log_open(&s->log, s->path);
	return (s->pid == -1 ? -1 : 0);
}

static void
srv_stop(struct srv *s)
{
	if (s->pid <= 0)
		return;
	(void)e2e_stop(s->pid, s->pfd, 2000);
	if (s->pfd != -1)
		(void)close(s->pfd);
	s->pid = 0;
	s->pfd = -1;
}

/* dhcp_serve in mode on ifname, its log new: 0 once it says it is up. */
static int
dhcp_start(const char *mode, const char *ifname)
{
	char	name[32];
	char	*argv[] = { V.dhcpd, (char *)ifname, (char *)mode,
		    (char *)"3600", (char *)"3600", NULL };

	srv_stop(&V.srv);
	(void)snprintf(name, sizeof(name), "srv.%d.log", ++V.nsrv);
	if (srv_spawn(&V.srv, name, argv) != 0)
		return (-1);
	return (e2e_log_wait(&V.srv.log, RE_SRV_UP, 0, 5000) == -1 ? -1 : 0);
}

/*
 * The lease is the net VM's, there: its neighbour entry dropped, one
 * datagram to it (which the net VM's rules drop, as they drop anything
 * new from the LAN) asks ARP, and the answer comes with the link's own
 * MAC.  A fixed second, no early out: with the net VM stopped, silence.
 */
static int
lease_present_on(const char *ifname)
{
	int	rv;

	if (e2e_ns_enter(V.uns) != 0)
		return (0);
	(void)e2e_neigh_del(ifname, LEASE);
	(void)e2e_udp_send(LEASE, 9, 0);
	e2e_sleep(1000);
	rv = e2e_neigh_reachable(ifname, LEASE, upl_mac);
	(void)e2e_ns_enter(V.base);
	return (rv);
}

static int
lease_present(void)
{
	return (lease_present_on(V.ups));
}

/*
 * The last "trunk: started (pid N)" line's N: the dom0's, as its log
 * says it (the pid namespace is the dom0's own); 0 for none.
 */
static pid_t
trunk_logpid(void)
{
	char		 line[512];
	const char	*p;

	last(RE_STARTED, 0, line, sizeof(line));
	p = strstr(line, "trunk: started (pid ");
	return (p == NULL ? 0 : (pid_t)strtol(p + 20, NULL, 10));
}

/*
 * A child the monitor started, its pid from a log line: the line is said
 * before the child's exec, or its drop, so it is swm-wl, root's, for a
 * moment yet.  Five seconds for it to become the role's -- comm, uid --
 * while it is still the monitor's child.  Its pidfd, or -1 said.  A VMM
 * is swm-vmm; a container's relay stays swm-wl, the monitor's copy,
 * dropped to the container's uid.
 */
static int
trust_role(pid_t pid, const char *comm, uid_t uid, const char *what)
{
	long long	until = e2e_ms() + 5000;
	int		fd;

	for (;;) {
		if ((fd = e2e_pid_trust(pid, V.r->mon, comm, uid,
		    V.r->mon_start)) != -1)
			return (fd);
		if (e2e_ppid(pid) != V.r->mon || e2e_ms() >= until)
			break;
		e2e_sleep(20);
	}
	printf("    %s pid %d from the log not trusted\n", what, (int)pid);
	return (-1);
}

static int
trust_vmm(pid_t pid, uid_t uid, const char *what)
{
	return (trust_role(pid, "swm-vmm", uid, what));
}

/*
 * The trunk: the last "trunk: started" line's pid, trusted as the
 * monitor's swm-vmm of the trunk's uid, started after the monitor.
 * Its pidfd in *pfd; 0 when there is none or it is not trusted.
 */
static pid_t
trunk_pid(int *pfd)
{
	pid_t	pid;
	int	fd;

	if ((pid = e2e_ns_pid(trunk_logpid())) <= 0)
		return (0);
	if ((fd = trust_vmm(pid, TRUNK_UID, "trunk")) == -1)
		return (0);
	if (pfd != NULL)
		*pfd = fd;
	else
		(void)close(fd);
	return (pid);
}

/* A session's launched pid from its line, trusted as comm and uid. */
static pid_t
launched_as(const char *name, const char *comm, uid_t uid, int *pfd)
{
	char	re[256], line[512];
	char	*p;
	pid_t	pid;
	int	fd;

	last(re_f(re, sizeof(re), RE_LAUNCHED_F, name), 0, line, sizeof(line));
	if ((p = strstr(line, ": launched (pid ")) == NULL)
		return (0);
	pid = e2e_ns_pid((pid_t)strtol(p + 16, NULL, 10));
	if ((fd = trust_role(pid, comm, uid, name)) == -1)
		return (0);
	if (pfd != NULL)
		*pfd = fd;
	else
		(void)close(fd);
	return (pid);
}

/* A session's VMM. */
static pid_t
launched(const char *name, uid_t uid, int *pfd)
{
	return (launched_as(name, "swm-vmm", uid, pfd));
}

/* Wait two minutes for a session to launch or fail: 0 launched. */
static int
wait_launch(const char *name)
{
	char		re[256], fre[256];
	long long	until = e2e_ms() + 120000;

	(void)re_f(re, sizeof(re), RE_LAUNCHED_F, name);
	(void)re_f(fre, sizeof(fre), RE_LAUNCHFAIL_F, name);
	while (e2e_ms() < until) {
		stop_check();
		if (seen(re, 0))
			return (0);
		if (seen(fre, 0))
			return (-1);
		e2e_sleep(200);
	}
	return (-1);
}

/* Wait ten seconds for a session's cgroup to go. */
static int
wait_released(const char *name)
{
	char		path[256];
	struct stat	st;
	long long	until = e2e_ms() + 10000;

	(void)snprintf(path, sizeof(path), CG_ROOT "/%s", name);
	while (e2e_ms() < until) {
		if (stat(path, &st) == -1)
			return (0);
		e2e_sleep(100);
	}
	return (-1);
}

/* The socket inode behind the fd a process's argv names after flag. */
static unsigned long
argfd_ino(pid_t pid, const char *flag)
{
	char	v[32];

	if (pid <= 0 || e2e_argafter(pid, flag, v, sizeof(v)) != 0)
		return (0);
	return (e2e_fdino(pid, atoi(v)));
}

static int
pair(unsigned long ino, pid_t a, pid_t b)
{
	pid_t	p[2] = { a, b };

	return (e2e_held_by(ino, p, 2));
}

static int
alone(unsigned long ino, pid_t a)
{
	return (e2e_held_by(ino, &a, 1));
}

static int
held_by_none(unsigned long ino)
{
	pid_t	p[8];

	return (e2e_holders(ino, p, 8) == 0);
}

/*
 * The virtio-serial port named name, opened: /dev/vportNpM, the port
 * whose sysfs name it is (L1 has no udev to link /dev/virtio-ports).
 * Its fd, or -1.
 */
static int
vport_open(const char *name)
{
	char		 path[PATH_MAX], v[128];
	struct dirent	*d;
	DIR		*dp;
	ssize_t		 n;
	int		 fd = -1, nf;

	if ((dp = opendir("/sys/class/virtio-ports")) == NULL)
		return (-1);
	while (fd == -1 && (d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
		    "/sys/class/virtio-ports/%s/name", d->d_name);
		if ((nf = open(path, O_RDONLY | O_CLOEXEC)) == -1)
			continue;
		n = read(nf, v, sizeof(v) - 1);
		(void)close(nf);
		if (n <= 0)
			continue;
		v[n] = '\0';
		v[strcspn(v, "\n")] = '\0';
		if (strcmp(v, name) != 0)
			continue;
		(void)snprintf(path, sizeof(path), "/dev/%s", d->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
	}
	(void)closedir(dp);
	return (fd);
}

/* Whether a QMP line carries "id": N, tag, whole, wherever it sits. */
static int
id_is(const char *line, const char *tag)
{
	const char	*p;
	size_t		 len = strlen(tag);

	for (p = line; (p = strstr(p, tag)) != NULL; p += len)
		if (p[len] == '}' || p[len] == ',')
			return (1);
	return (0);
}

/*
 * QEMU's own monitor, L1's (test_vm_switch_boot.sh): exec, with its
 * arguments args (a JSON object, or NULL), as one QMP line on its
 * virtio-serial port, tagged with an id of its own; its answer is the
 * line that carries that id, read past any event or a late answer to an
 * earlier command, ten seconds at most.  The port opened, and the
 * capabilities negotiated past QEMU's greeting, at the first.  0
 * answered "return", or -1.
 */
static int
qmp(const char *exec, const char *args)
{
	static int	fd = -1, id;
	char		buf[4096], cmd[512], tag[32], *nl;
	size_t		have = 0;
	struct pollfd	p;
	long long	until, left;
	ssize_t		n;
	int		len;

	if (fd == -1) {
		if ((fd = vport_open(QMP_PORT)) == -1)
			return (-1);
		if (qmp("qmp_capabilities", NULL) != 0) {
			(void)close(fd);
			fd = -1;
			return (-1);
		}
	}
	id++;
	len = snprintf(cmd, sizeof(cmd), "{\"execute\":\"%s\"%s%s,\"id\":%d}\n",
	    exec, args != NULL ? ",\"arguments\":" : "", args != NULL ? args :
	    "", id);
	(void)snprintf(tag, sizeof(tag), "\"id\": %d", id);
	if (len < 0 || (size_t)len >= sizeof(cmd) ||
	    write(fd, cmd, (size_t)len) != len)
		return (-1);
	p.fd = fd;
	p.events = POLLIN;
	for (until = e2e_ms() + 10000; (left = until - e2e_ms()) > 0;) {
		if (poll(&p, 1, (int)left) != 1 ||
		    (n = read(fd, buf + have, sizeof(buf) - 1 - have)) <= 0)
			return (-1);
		have += (size_t)n;
		buf[have] = '\0';
		while ((nl = strchr(buf, '\n')) != NULL) {
			*nl = '\0';
			if (id_is(buf, tag))
				return (strstr(buf, "\"return\":") != NULL ?
				    0 : -1);
			have -= (size_t)(nl + 1 - buf);
			memmove(buf, nl + 1, have + 1);
		}
		if (have == sizeof(buf) - 1)
			have = 0;	/* a line past the buffer: not ours */
	}
	return (-1);
}

/* The uplink's carrier, the e1000e's hub port ("up"), down or up. */
static int
uplink_link(int up)
{
	return (qmp("set_link", up ? "{\"name\":\"up\",\"up\":true}" :
	    "{\"name\":\"up\",\"up\":false}"));
}

/* The last part of a sysfs link of the uplink's, into out; 0, or -1. */
static int
upl_link(const char *what, char *out, size_t len)
{
	char	path[128], link[PATH_MAX], *b;
	ssize_t	n;

	(void)snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/%s",
	    UPL_ADDR, what);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[n] = '\0';
	b = strrchr(link, '/');
	return (strlcpy(out, b != NULL ? b + 1 : link, len) < len ? 0 : -1);
}

/*
 * Whether the trunk holds the uplink whole (devroute: the box's NIC the
 * dom0 holds, given through VFIO): -A names the e1000e's address and -V
 * its group; the NIC on vfio-pci; its device descriptor the trunk's
 * alone.  1 or 0, *why the first check that failed.
 */
static int
uplink_given(pid_t trunk, const char **why)
{
	pid_t	p[4];
	char	a[64], drv[32];

	*why = "no -A naming " UPL_ADDR;
	if (trunk <= 0 || e2e_argafter(trunk, "-A", a, sizeof(a)) != 0 ||
	    strcmp(a, UPL_ADDR) != 0)
		return (0);
	*why = "no -V";
	if (e2e_argafter(trunk, "-V", a, sizeof(a)) != 0)
		return (0);
	*why = "not on vfio-pci";
	if (upl_link("driver", drv, sizeof(drv)) != 0 ||
	    strcmp(drv, "vfio-pci") != 0)
		return (0);
	*why = "its device descriptor not the trunk's alone";
	if (e2e_vfio_holders(UPL_ADDR, p, 4) != 1 || p[0] != trunk)
		return (0);
	*why = NULL;
	return (1);
}

/*
 * The uplink's group file held by no process: the monitor's copy gone at
 * the give, the trunk's closed past its setup (vmm/vfio.c).  The holders
 * walk's count: 0, or how many hold it (-1 unread).
 */
static int
uplink_group_held(void)
{
	pid_t	p[4];
	char	grp[32], path[64];

	if (upl_link("iommu_group", grp, sizeof(grp)) != 0)
		return (-1);
	(void)snprintf(path, sizeof(path), "/dev/vfio/%s", grp);
	return (e2e_ino_holders(path, p, 4));
}

static void
say_holders(const char *what, unsigned long ino)
{
	pid_t	p[16];
	int	n, i;
	char	buf[256];
	size_t	o = 0;

	buf[0] = '\0';
	n = e2e_holders(ino, p, 16);
	for (i = 0; i < n && o < sizeof(buf) - 16; i++)
		o += (size_t)snprintf(buf + o, sizeof(buf) - o, " %d",
		    (int)p[i]);
	tally_detail("%s %lu:%s%s", what, ino, n < 0 ? " (unread)" : "", buf);
}

/* The monitor's child that runs as _swm: the compositor. */
static pid_t
compositor(void)
{
	pid_t	kids[64];
	uid_t	u[4];
	gid_t	g[4];
	int	n, i;

	n = e2e_children(V.r->mon, kids, 64);
	for (i = 0; i < n; i++)
		if (e2e_ids(kids[i], u, g) == 0 && u[1] == V.swm_uid)
			return (kids[i]);
	return (0);
}

/*
 * A wtype, root's, a client of the dom0's compositor: its display the
 * socket in the dom0's /run/swm, reached through the monitor's root
 * (/proc/<pid>/root, root's to cross), by its path; bounded; into the
 * running log.
 */
static void
wtype(char *const args[])
{
	struct e2e_child	c;
	char			*argv[16], *envp[8], bufs[1][PATH_MAX + 32];
	char			xdg[PATH_MAX], wd[PATH_MAX];
	pid_t			pid;
	int			fd, pfd = -1, i, st;

	argv[0] = V.wtype;
	for (i = 0; args[i] != NULL && i < 14; i++)
		argv[i + 1] = args[i];
	argv[i + 1] = NULL;
	(void)snprintf(xdg, sizeof(xdg),
	    "XDG_RUNTIME_DIR=/proc/%d/root/run/swm", (int)V.r->mon);
	(void)snprintf(wd, sizeof(wd),
	    "WAYLAND_DISPLAY=/proc/%d/root/run/swm/%s", (int)V.r->mon,
	    V.r->sock);
	op_env(envp, bufs, xdg, wd);
	fd = open(V.r->log_path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.envp = envp;
	c.netns = -1;
	c.out = fd;
	c.in = -1;
	pid = e2e_spawn(&c, &pfd);
	if (fd != -1)
		(void)close(fd);
	if (pid <= 0) {
		printf("    wtype did not start: %s\n", strerror(errno));
		return;
	}
	/* It ends of itself; ten seconds, then it is stopped. */
	if (pfd != -1 && e2e_pidfd_wait(pfd, 10000) != 0) {
		stop_check();
		printf("    wtype did not end in 10 s\n");
	}
	st = e2e_stop(pid, pfd, 1000);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
		printf("    wtype ended with status 0x%x\n", st);
	if (pfd != -1)
		(void)close(pfd);
}

/* Workspace ws shown, then MOD+Shift+key: the program runs there. */
static void
keys(const char *ws, const char *key)
{
	char	*a1[] = { (char *)"-M", (char *)"logo", (char *)"-k",
		    (char *)ws, (char *)"-m", (char *)"logo", NULL };
	char	*a2[] = { (char *)"-M", (char *)"logo", (char *)"-M",
		    (char *)"shift", (char *)"-k", (char *)key, (char *)"-m",
		    (char *)"shift", (char *)"-m", (char *)"logo", NULL };

	wtype(a1);
	e2e_sleep(500);
	wtype(a2);
}

/*
 * Show workspace ws, run key's program there, and wait a minute for a
 * new line from that workspace's session: a program run anywhere else
 * is not counted, so a switch the compositor had not taken yet is a
 * failure with its evidence, not a pass.  The line into buf.
 */
static int
run_in_client(const char *ws, const char *key, const char *fmt,
    const char *session, char *buf, size_t len)
{
	char	re[256];
	size_t	m = mark();
	long	at;

	(void)re_f(re, sizeof(re), fmt, session);
	keys(ws, key);
	at = wait_re(re, m, 60000);
	e2e_log_line(L(), at, buf, len);
	return (at == -1 ? -1 : 0);
}

/*
 * A probe with the host's witness: a probe's verdict is its guest's
 * word, and the net VM under test could print any line.  The uplink's
 * server end sees what crossed the wire: the SYNs from the lease to the
 * host past it (nat), and from any source -- NATed or not -- to the
 * LAN's server (lan), which the net VM must never let out.  A count is
 * -1 when the witness could not open, or dropped a frame.
 */
struct wit {
	int	nat;
	int	lan;
};

static int
probe_in_client(const char *ws, const char *key, const char *fmt,
    const char *session, char *buf, size_t len, struct wit *w)
{
	int	fn = -1, fl = -1, rv;

	if (e2e_ns_enter(V.uns) == 0) {
		fn = e2e_syn_open(V.ups);
		fl = e2e_syn_open(V.ups);
		(void)e2e_ns_enter(V.base);
	}
	rv = run_in_client(ws, key, fmt, session, buf, len);
	w->nat = fn == -1 ? -1 : e2e_syn_count(fn, LEASE, NET, 9);
	w->lan = fl == -1 ? -1 : e2e_syn_count(fl, 0, SRV_ADDR, 9);
	if (fn != -1)
		(void)close(fn);
	if (fl != -1)
		(void)close(fl);
	return (rv);
}

/*
 * The monitor trusts its tree, and the tree's VMM, only if they and every
 * directory above them are root's or the operator's and no group or other
 * can write them but a sticky directory; a VMM, or a directory above it,
 * the trunk's uid cannot run or search, has no trunk either.
 */
static int
tree_ok(const char *path, int others_x, char *bad, size_t len)
{
	char		p[PATH_MAX], *s;
	struct stat	st;
	int		ok = 1;

	(void)strlcpy(p, path, sizeof(p));
	for (;;) {
		if (stat(p, &st) != 0 ||
		    (st.st_uid != 0 && st.st_uid != V.op.uid) ||
		    ((st.st_mode & 022) != 0 && !(S_ISDIR(st.st_mode) &&
		    (st.st_mode & S_ISVTX) != 0)) ||
		    (others_x && (st.st_mode & 01) == 0)) {
			(void)strlcat(bad, " ", len);
			(void)strlcat(bad, p, len);
			ok = 0;
		}
		if (strcmp(p, "/") == 0)
			break;
		if ((s = strrchr(p, '/')) == NULL)
			break;
		if (s == p)
			s[1] = '\0';
		else
			*s = '\0';
	}
	return (ok);
}

/* The index's fourth field for a name, as a path under root's build/kernel. */
static int
kernel_file(const char *root, const char *name, char *out, size_t len)
{
	char	path[PATH_MAX], line[1024], f1[128], f4[512];
	FILE	*f;
	int	rv = -1;

	(void)snprintf(path, sizeof(path), "%s/build/kernel/index", root);
	if ((f = fopen(path, "re")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%127s %*s %*s %511s", f1, f4) == 2 &&
		    strcmp(f1, name) == 0) {
			(void)snprintf(out, len, "%s/build/kernel/%s", root,
			    f4);
			rv = access(out, R_OK) == 0 ? 0 : -1;
			break;
		}
	(void)fclose(f);
	return (rv);
}

/* A program on PATH, into out. */
static int
on_path(const char *name, char *out, size_t len)
{
	static const char	*dirs[] = {
		"/usr/local/bin", "/usr/bin", "/bin", "/usr/local/sbin",
		"/usr/sbin", "/sbin"
	};
	size_t			i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)snprintf(out, len, "%s/%s", dirs[i], name);
		if (access(out, X_OK) == 0)
			return (0);
	}
	return (-1);
}

/*
 * A live session owns the cgroup tree: a test's cleanup there would tear
 * it down.  A session cgroup with a process in it is a live session.
 */
static void
cgroup_guard(int *made_root)
{
	static const char	*ours[] = { SW, SW2, NO, "net.trunk" };
	char			 path[PATH_MAX], buf[64];
	struct dirent		*d;
	struct stat		 st;
	DIR			*dp;
	size_t			 i;
	int			 fd;
	ssize_t			 n;

	*made_root = stat(CG_ROOT, &st) != 0;
	if (*made_root)
		return;
	for (i = 0; i < sizeof(ours) / sizeof(ours[0]); i++) {
		(void)snprintf(path, sizeof(path), CG_ROOT "/%s", ours[i]);
		if (stat(path, &st) == 0)
			tally_skip("%s is there: a run not swept, or a live "
			    "session's; refusing", path);
	}
	if ((dp = opendir(CG_ROOT)) == NULL)
		return;
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.' || d->d_type != DT_DIR)
			continue;
		(void)snprintf(path, sizeof(path), CG_ROOT "/%s/cgroup.procs",
		    d->d_name);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) == -1)
			continue;
		n = read(fd, buf, sizeof(buf));
		(void)close(fd);
		if (n > 0)
			tally_skip("a live session owns " CG_ROOT " (%s); "
			    "refusing to run a cgroup/VM test beside it",
			    d->d_name);
	}
	(void)closedir(dp);
}

/*
 * The second client's resolv.conf made systemd-resolved's link, which
 * dangles until its PID 1 makes the gateway's file where it points.  The
 * volume is fresh -- no guest has written it -- so the host may mount it
 * this once: detached (fsmount, no mount point to swap), on a loop that
 * clears itself, and etc reached below its root alone (openat2: no link
 * followed, none out of it) -- a volume made from a rootfs whose etc is
 * a link to /etc never reaches the host's.
 */
static int
stub_link(const char *img)
{
	struct loop_config	lc;
	struct open_how		how;
	char			dev[64];
	pid_t			pid;
	int			st, ctl, lfd = -1, ffd, n, tries, fs, mfd, efd;

	if ((pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if ((ffd = open(img, O_RDWR | O_CLOEXEC)) == -1 ||
		    (ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC)) == -1)
			_exit(2);
		for (tries = 0; tries < 8 && lfd == -1; tries++) {
			if ((n = ioctl(ctl, LOOP_CTL_GET_FREE)) < 0)
				_exit(3);
			(void)snprintf(dev, sizeof(dev), "/dev/loop%d", n);
			if ((lfd = open(dev, O_RDWR | O_CLOEXEC)) == -1)
				continue;
			memset(&lc, 0, sizeof(lc));
			lc.fd = (uint32_t)ffd;
			lc.info.lo_flags = LO_FLAGS_AUTOCLEAR;
			if (ioctl(lfd, LOOP_CONFIGURE, &lc) != 0) {
				(void)close(lfd);
				lfd = -1;
			}
		}
		if (lfd == -1)
			_exit(4);
		if ((fs = fsopen("xfs", FSOPEN_CLOEXEC)) == -1 ||
		    fsconfig(fs, FSCONFIG_SET_STRING, "source", dev, 0) != 0 ||
		    fsconfig(fs, FSCONFIG_CMD_CREATE, NULL, NULL, 0) != 0 ||
		    (mfd = fsmount(fs, FSMOUNT_CLOEXEC, MOUNT_ATTR_NODEV |
		    MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC)) == -1)
			_exit(5);
		memset(&how, 0, sizeof(how));
		how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
		how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS |
		    RESOLVE_NO_XDEV;
		if ((efd = (int)syscall(SYS_openat2, mfd, "etc", &how,
		    sizeof(how))) == -1)
			_exit(6);
		if (unlinkat(efd, "resolv.conf", 0) != 0 && errno != ENOENT)
			_exit(7);
		n = symlinkat("../run/systemd/resolve/stub-resolv.conf", efd,
		    "resolv.conf");
		_exit(n == 0 ? 0 : 8);
	}
	if (waitpid(pid, &st, 0) != pid)
		return (-1);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("    stub_link: step %d failed\n",
		    WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return (-1);
	}
	return (0);
}

/* One volume a VM, owned by its session uid. */
static int
volumes(void)
{
	static const struct { const char *n; uid_t u; } vs[] = {
		{ NO, NO_UID }, { SW, SW_UID }, { SW2, SW2_UID }
	};
	struct e2e_child	 c;
	char			 img[PATH_MAX], lp[PATH_MAX];
	char			*argv[9], *envp[4], bufs[1][PATH_MAX + 32];
	size_t			 i;
	pid_t			 pid;
	int			 fd, st;

	for (i = 0; i < sizeof(vs) / sizeof(vs[0]); i++) {
		(void)snprintf(img, sizeof(img), "%s/%s.img", V.voldir,
		    vs[i].n);
		(void)snprintf(lp, sizeof(lp), "%s/vol.%s.log", V.run,
		    vs[i].n);
		if ((fd = run_file(lp, 0)) == -1)
			return (-1);
		argv[0] = (char *)"/bin/sh";
		argv[1] = (char *)"-c";
		argv[2] = (char *)E2E_MAKE_VOLUME;
		argv[3] = (char *)"sh";
		argv[4] = V.root;
		argv[5] = V.rootfs;
		argv[6] = img;
		argv[7] = (char *)"4G";
		argv[8] = NULL;
		op_env(envp, bufs, NULL, NULL);
		memset(&c, 0, sizeof(c));
		c.argv = argv;
		c.envp = envp;
		c.netns = -1;
		c.out = fd;
		c.in = -1;
		pid = e2e_spawn(&c, NULL);
		(void)close(fd);
		st = -1;
		if (pid > 0)
			(void)waitpid(pid, &st, 0);
		if (pid <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			printf("    make volume failed; its log %s\n", lp);
			return (-1);
		}
		if (strcmp(vs[i].n, SW2) == 0 && stub_link(img) != 0) {
			printf("    the second client's resolv.conf not made a "
			    "link\n");
			return (-1);
		}
		if (chown(img, vs[i].u, vs[i].u) != 0 || chmod(img, 0600) != 0)
			return (-1);
	}
	return (chmod(V.voldir, 0755));
}

/* The config's head, and one session's lines. */
static void
conf_head(FILE *f)
{
	fprintf(f, "bar_enabled\t\t= 0\n");
	/* No real seat headless: a band that grabbed the keyboard would be a
	 * lockout no wtype key could clear, so its bindings would not fire. */
	fprintf(f, "guru_grab\t\t= 0\n");
	fprintf(f, "modkey\t\t\t= Mod4\n");
	fprintf(f, "wayland_output_width\t= 1024\n");
	fprintf(f, "wayland_output_height\t= 768\n");
}

static void
conf_session(FILE *f, const char *n, const char *role, uid_t uid)
{
	fprintf(f, "session_isolation[%s]\t= vm\n", n);
	fprintf(f, "session_daemon[%s]\t= %s\n", n, V.vmm);
	fprintf(f, "session_kernel[%s]\t= %s\n", n, V.blob);
	fprintf(f, "session_disk[%s]\t= %s/%s.img\n", n, V.voldir, n);
	fprintf(f, "session_net[%s]\t= %s\n", n, role);
	fprintf(f, "session_uid[%s]\t= %u\n", n, (unsigned)uid);
}

static void
conf_prog(FILE *f, const char *name, const char *body, const char *key)
{
	fprintf(f, "program[%s]\t\t= bash -c '%s'\n", name, body);
	fprintf(f, "bind[%s]\t\t= MOD+Shift+%s\n", name, key);
}

/*
 * A config in the staged tree's etc, root's, no group or other write:
 * the monitor takes net_uplink only from a file no one but root or the
 * operator -- the owner of the tree's swm-wl, root -- can change, up to
 * /.  wm_start keeps a copy in the kept directory.
 */
static FILE *
conf_open(const char *name)
{
	int	fd;

	(void)snprintf(V.conf, sizeof(V.conf), "%s/etc/%s", V.tree, name);
	if ((fd = run_file(V.conf, 0)) == -1)
		return (NULL);
	return (fdopen(fd, "w"));
}

_Static_assert(KEYS_SCREEN_HASH_LEN <= KEYS_DISK_KEY_LEN,
    "one zero array for the handoff's screen hash and disk key");

/*
 * What the stub and the install leave the dom0 (keys.h, "the boot
 * handoff"; installer/provision.c, nic_records), laid down before each
 * start: /swm-handoff, root's, 0400, the run's world master, which the
 * monitor reads and unlinks; and /swmdata/gpu, root's, 0700, each NIC
 * with no ROM image (gpu_rom_nics) its record sealed under that master,
 * as the install seals one, so its probe finds it approved and the net
 * VM takes it; swmdata a bind of the scratch disk's, as the dom0 opens
 * only a mount there.  L1's root is its own (vmsw_l1).  0, or -1.
 */
static int
dom0_lay(void)
{
	static const uint8_t	 zero[KEYS_DISK_KEY_LEN];
	static int		 bound;
	struct gpu_rom_id	 nic[GPU_ROM_NICS_MAX];
	struct gpu_rom_rec	 rec;
	uint8_t			 buf[KEYS_HANDOFF_LEN], env[512];
	char			 name[KEYS_BLOB_NAME_LEN + 1];
	size_t			 len;
	int			 n, i, ok, gfd = -1, fd, rv = -1;

	if (keys_handoff_build(V.master, zero, zero, NULL, buf) != 0)
		goto out;
	(void)unlink(KEYS_HANDOFF_PATH);
	if ((fd = open(KEYS_HANDOFF_PATH, O_WRONLY | O_CREAT | O_EXCL |
	    O_NOFOLLOW | O_CLOEXEC, 0400)) == -1)
		goto out;
	ok = write(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf);
	if (close(fd) != 0 || !ok)
		goto out;
	/* swmdata a mount, as the dom0 takes it: the scratch disk's, once. */
	if (!bound && ((mkdir("/scratch/swmdata", 0700) != 0 &&
	    errno != EEXIST) || (mkdir(SESSION_SWMDATA_ROOT, 0700) != 0 &&
	    errno != EEXIST) ||
	    mount("/scratch/swmdata", SESSION_SWMDATA_ROOT, NULL, MS_BIND,
	    NULL) != 0))
		goto out;
	bound = 1;
	if ((mkdir(SESSION_SWMDATA_ROOT "/" SESSION_GPU_DIR, 0700) != 0 &&
	    errno != EEXIST) || (gfd = open(SESSION_SWMDATA_ROOT "/"
	    SESSION_GPU_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1 ||
	    (n = gpu_rom_nics("/sys", nic, sizeof(nic) / sizeof(nic[0]))) < 0)
		goto out;
	for (i = 0; i < n; i++) {
		memset(&rec, 0, sizeof(rec));
		rec.id = nic[i];
		rec.src = GPU_ROM_SRC_NONE;
		rec.when = (uint64_t)time(NULL);
		if ((len = gpu_rom_rec_seal(V.master, &rec, name, env,
		    sizeof(env))) == 0)
			goto out;
		(void)unlinkat(gfd, name, 0);
		if ((fd = openat(gfd, name, O_WRONLY | O_CREAT | O_EXCL |
		    O_NOFOLLOW | O_CLOEXEC, 0600)) == -1)
			goto out;
		ok = write(fd, env, len) == (ssize_t)len;
		if (close(fd) != 0 || !ok)
			goto out;
	}
	rv = 0;
out:
	explicit_bzero(buf, sizeof(buf));
	if (gfd != -1)
		(void)close(gfd);
	return (rv);
}

/*
 * The dom0's log, as the appliance keeps it: PID 1 writes every line of
 * its own, the monitor's, the compositor's and the sessions' into the
 * kernel log (dom0_pid1_bringup), so a child copies each record's text
 * from now on into fd, the run's log.  The record's header (priority,
 * sequence, time) and its dictionary lines are left out: what is left
 * is the line as written.  It ends when *end, a pipe's write end, is
 * closed (wm_stop, past the dom0's reap): the records written by then
 * copied first.  Its pid, or -1.
 */
static pid_t
kmsg_relay(int fd, int *end)
{
	struct pollfd	pf[2];
	char		rec[8192], *p, *e;
	ssize_t		n;
	pid_t		pid;
	int		kfd, pp[2], gone;

	if (pipe2(pp, O_CLOEXEC) != 0)
		return (-1);
	if ((kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC)) ==
	    -1 || lseek(kfd, 0, SEEK_END) == -1 || (pid = fork()) == -1) {
		if (kfd != -1)
			(void)close(kfd);
		(void)close(pp[0]);
		(void)close(pp[1]);
		return (-1);
	}
	if (pid != 0) {
		(void)close(kfd);
		(void)close(pp[0]);
		*end = pp[1];
		return (pid);
	}
	/* The relay never needs the run's world master. */
	explicit_bzero(V.master, sizeof(V.master));
	/* The kernel log, the run's log and the pipe at 0, 1 and 2 alone. */
	(void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (dup2(kfd, 0) == -1 || dup2(fd, 1) == -1 || dup2(pp[0], 2) == -1 ||
	    syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
		_exit(1);
	pf[0].fd = 0;
	pf[0].events = POLLIN;
	pf[1].fd = 2;
	pf[1].events = POLLIN;
	for (;;) {
		if (poll(pf, 2, -1) == -1 && errno != EINTR)
			_exit(1);
		gone = pf[1].revents != 0;
		while ((n = read(0, rec, sizeof(rec) - 1)) > 0 ||
		    (n == -1 && (errno == EPIPE || errno == EINTR))) {
			if (n <= 0)
				continue;	/* overrun: records lost */
			rec[n] = '\0';
			if ((p = strchr(rec, ';')) == NULL)
				continue;
			p++;
			if ((e = strchr(p, '\n')) == NULL)
				e = rec + n;
			*e++ = '\n';
			(void)!write(1, p, (size_t)(e - p));
		}
		if (gone)
			_exit(0);
	}
}

/* The relay told to end and reaped: what the kernel log holds copied. */
static void
relay_end(struct run *r)
{
	if (r->kmsg <= 0)
		return;
	(void)close(r->kmsg_end);
	(void)waitpid(r->kmsg, NULL, 0);
	r->kmsg = 0;
	r->kmsg_end = -1;
}

/*
 * The dom0, as the appliance boots it: PID 1 of a PID namespace, its
 * log the kernel's (kmsg_relay), spawned as root with an envp from
 * nothing: headless, its runtime dir the run's, the operator named as
 * sudo names one.  Its output into a log new for this start.
 */
static int
wm_start(struct run *r, const char *logname)
{
	struct e2e_child	 c;
	char			*argv[4], *envp[16];
	char			 e[8][PATH_MAX + 32];
	int			 fd, n = 0, a;

	memset(r, 0, sizeof(*r));
	r->wmpfd = -1;
	r->kmsg_end = -1;
	/* The config, for the record: kept once, as the tree's is swept. */
	run_path(e[0], sizeof(e[0]), strrchr(V.conf, '/') + 1);
	if (copy_file(V.conf, e[0], 0644) != 0 && errno != EEXIST)
		return (-1);
	run_path(r->log_path, sizeof(r->log_path), logname);
	if ((fd = run_file(r->log_path, O_APPEND)) == -1)
		return (-1);
	(void)e2e_log_open(&r->log, r->log_path);
	V.r = r;
	envp[n++] = env_path;
	envp[n++] = (char *)"WLR_BACKENDS=headless";
	envp[n++] = (char *)"WLR_RENDERER=pixman";
	(void)snprintf(e[0], sizeof(e[0]), "XDG_RUNTIME_DIR=%s", V.work);
	(void)snprintf(e[1], sizeof(e[1]), "HOME=%s", V.op.home);
	(void)snprintf(e[2], sizeof(e[2]), "USER=%s", V.op.name);
	(void)snprintf(e[3], sizeof(e[3]), "LOGNAME=%s", V.op.name);
	(void)snprintf(e[4], sizeof(e[4]), "SUDO_UID=%u", (unsigned)V.op.uid);
	(void)snprintf(e[5], sizeof(e[5]), "SUDO_GID=%u", (unsigned)V.op.gid);
	(void)snprintf(e[6], sizeof(e[6]), "SUDO_USER=%s", V.op.name);
	for (a = 0; a < 7; a++)
		envp[n++] = e[a];
	envp[n] = NULL;
	argv[0] = V.swm_wl;
	argv[1] = (char *)"-f";
	argv[2] = V.conf;
	argv[3] = NULL;
	memset(&c, 0, sizeof(c));
	c.argv = argv;
	c.envp = envp;
	c.netns = -1;
	c.out = fd;
	c.in = -1;
	c.init = 1;
	if (dom0_lay() != 0) {
		printf("    the handoff and the NICs' records not laid: %s\n",
		    strerror(errno));
		(void)close(fd);
		return (-1);
	}
	if ((r->kmsg = kmsg_relay(fd, &r->kmsg_end)) > 0)
		r->wm = e2e_spawn(&c, &r->wmpfd);
	(void)close(fd);
	if (r->wm <= 0) {
		relay_end(r);
		return (-1);
	}
	r->mon = r->wm;
	r->mon_start = e2e_start(r->mon);
	return (0);
}

/* Wait a minute for the compositor's display: 0, its socket in r->sock. */
static int
wm_display(struct run *r)
{
	char		line[512], path[PATH_MAX], *p;
	struct stat	st;
	long		at;

	at = wait_re(RE_WAYLAND, 0, 60000);
	if (at == -1)
		return (-1);
	e2e_log_line(L(), at, line, sizeof(line));
	if ((p = strstr(line, "Running on Wayland display ")) == NULL)
		return (-1);
	(void)strlcpy(r->sock, p + 27, sizeof(r->sock));
	/*
	 * A guest writes this log too: the name is a plain wayland-N, and
	 * a socket _swm owns in the dom0's runtime dir, /run/swm in its
	 * mount namespace -- never a path to another display.
	 */
	(void)snprintf(path, sizeof(path), "/proc/%d/root/run/swm/%s",
	    (int)r->mon, r->sock);
	if (!e2e_match("^wayland-[0-9]+$", r->sock) ||
	    lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode) ||
	    st.st_uid != V.swm_uid) {
		printf("    the display '%s' is not the run's\n", r->sock);
		r->sock[0] = '\0';
		return (-1);
	}
	return (0);
}

/*
 * The monitor told to end: TERM, and 32 seconds to stop each session in
 * turn (up to 5 s each) and quit, before a KILL.  With no sudo between,
 * a KILL reaches the monitor itself, and a monitor killed mid-teardown
 * leaves its VMMs to the next run.  Then its log's relay ended.
 */
static void
wm_stop(struct run *r)
{
	if (r->wm > 0) {
		(void)e2e_signal(r->wmpfd, SIGCONT);
		(void)e2e_signal(r->wmpfd, SIGTERM);
		if (e2e_pidfd_wait(r->wmpfd, 32000) != 0) {
			printf("    the monitor did not end in 32 s: KILLed\n");
			(void)e2e_signal(r->wmpfd, SIGKILL);
		}
		(void)e2e_stop(r->wm, r->wmpfd, 1000);
		(void)close(r->wmpfd);
		r->wmpfd = -1;
		r->wm = 0;
	}
	relay_end(r);
}

/* What a run left now: its count, each said when say. */
static int
left_now(int say)
{
	static const unsigned	 uids[] = { TRUNK_UID, SW_UID, NO_UID,
		SW2_UID, CT_UID };
	static const char	*cgs[] = { SW, SW2, NO, CT, "net.trunk" };
	char			 path[256];
	struct stat		 st;
	pid_t			 p[8];
	size_t			 i;
	int			 left = 0, n;

	for (i = 0; i < sizeof(uids) / sizeof(uids[0]); i++)
		if ((n = e2e_uid_procs(uids[i], p, 8)) != 0) {
			left++;
			if (say)
				tally_detail("uid %u: %d processes, pid %d",
				    uids[i], n, n > 0 ? (int)p[0] : -1);
		}
	for (i = 0; i < sizeof(cgs) / sizeof(cgs[0]); i++) {
		(void)snprintf(path, sizeof(path), CG_ROOT "/%s", cgs[i]);
		if (stat(path, &st) == 0) {
			left++;
			if (say)
				tally_detail("%s is there", path);
		}
	}
	return (left);
}

/*
 * Nothing of a run lives on into the next: no process of its uids, no
 * session cgroup, within ten seconds.  0, or -1.
 */
static int
gate(void)
{
	long long	until = e2e_ms() + 10000;

	while (left_now(0) != 0) {
		if (e2e_ms() >= until)
			return (-1);
		e2e_sleep(100);
	}
	return (0);
}

/* The link's name for a letter: swmu<pid><letter>. */
static void
lname(char *buf, char letter)
{
	(void)snprintf(buf, IFNAMSIZ, "swmu%d%c", (int)getpid(), letter);
}

/*
 * The servers' NIC (test_vm_switch_boot.sh): L1's virtio-net at srv_mac,
 * which L1 drives, its IOMMU group shared, so the dom0 holds none of it.
 * Its name in the netns ns into name: 0, or -1 (not there).
 */
static int
srv_find(int ns, char *name)
{
	struct if_nameindex	*ifs, *p;
	struct nl_link		 l;
	int			 rv = -1;

	if (e2e_ns_enter(ns) != 0)
		return (-1);
	if ((ifs = if_nameindex()) != NULL) {
		for (p = ifs; p->if_index != 0 && rv == -1; p++)
			if (nl_link_get(NULL, (int)p->if_index, &l) == 0 &&
			    memcmp(l.own, srv_mac, sizeof(srv_mac)) == 0) {
				(void)strlcpy(name, l.name, IFNAMSIZ);
				rv = 0;
			}
		if_freenameindex(ifs);
	}
	if (e2e_ns_enter(V.base) != 0)
		return (-1);
	return (rv);
}

/*
 * A run's netns closed: the servers' NIC, if it is there, goes back to
 * L1's as the netns is torn down (uplink_wire waits for it).
 */
static void
uplink_ns_close(int ns)
{
	if (ns == -1)
		return;
	if (ns == V.srvns)
		V.srvns = -1;
	(void)close(ns);
}

/*
 * The uplink's wire: the uplink is qemu's e1000e on the servers' QEMU
 * hub, which the dom0 holds and the net VM takes whole -- never a link
 * here.  Its other end is the servers' NIC, moved from where the last
 * run left it (L1's netns, or a servers' netns, which gives it back to
 * L1's as it goes) into this run's, V.uns, as ups, at 10.9.0.1/24, the
 * hosts past the uplink on its lo.  Its frames go whole: on QEMU's hub a
 * virtio-net has no checksum offload (QEMU completes a frame before the
 * hub), so there is none to turn off.
 */
static int
uplink_wire(const char *ups, int with_hosts)
{
	char		now[IFNAMSIZ];
	long long	until;
	int		from = -1, rv;

	/*
	 * Where the last run left it, or L1's netns: a netns closed while
	 * it held the NIC gives it back as the netns is torn down, a moment
	 * later.  Ten seconds.
	 */
	for (until = e2e_ms() + 10000; from == -1 && e2e_ms() < until;) {
		if (srv_find(V.base, now) == 0)
			from = V.base;
		else if (V.srvns != -1 && srv_find(V.srvns, now) == 0)
			from = V.srvns;
		else
			e2e_sleep(100);
	}
	if (from == -1 || e2e_ns_enter(from) != 0)
		return (-1);
	rv = e2e_link_move(now, ups, V.uns);
	if (e2e_ns_enter(V.base) != 0 || rv != 0)
		return (-1);
	V.srvns = V.uns;
	if (e2e_ns_enter(V.uns) != 0)
		return (-1);
	rv = e2e_addr_up(ups, SRV_ADDR, 24) == 0 &&
	    e2e_link_set("lo", 1) == 0 &&
	    e2e_addr_add("lo", NET, 32) == 0 &&
	    (!with_hosts || (e2e_addr_add("lo", RESOLVER, 32) == 0 &&
	    e2e_addr_add("lo", NTPS, 32) == 0 &&
	    e2e_addr_add("lo", NTPC, 32) == 0)) ? 0 : -1;
	if (e2e_ns_enter(V.base) != 0)
		return (-1);
	return (rv);
}

/* The first matches of re past since, each line's number field n. */
static int
field_after(const char *line, const char *key, long long *v)
{
	const char	*p = strstr(line, key);

	if (p == NULL)
		return (-1);
	*v = strtoll(p + strlen(key), NULL, 10);
	return (0);
}

/*
 * Run 1: the none VM and two switch clients, the uplink and its servers:
 * rows 1-50.
 */
static void
run1(void)
{
	struct wit	 w;
	const char	*uw = NULL;
	char		 re[256], line[1024], v[128], want[128];
	unsigned long	 peer1 = 0, peer2 = 0, ctlv, ctlm = 0, busv;
	unsigned long	 busc, ctlv2, ctlm2, busv2, s_want[8], s_got[16];
	int		 mon_caps_ok;
	uint64_t	 caps[5], own[5];
	long long	 tstart, t, kb = -1, mx = -1, bk = -1, tw = -1, need;
	long long	 step;
	size_t		 m, m_kill, m2, m3, m4;
	pid_t		 vpid, v2pid, tpid, tpid2, comp;
	int		 vpfd = -1, v2pfd = -1, tpfd = -1, tpfd2 = -1;
	int		 i, n, ok, ok2, up, tags[64], ntags, down;
	long		 at, at2;

	if (wm_start(&V.r1, "wm.log") != 0 || wm_display(&V.r1) != 0) {
		show(".", 0, 5);
		tally_fail("the compositor did not start on the switch config");
		tally_skip_note(PLAN_RUN1 - 1, "no compositor to read");
		V.row = PLAN_RUN1;
		wm_stop(&V.r1);
		return;
	}

	/*
	 * 3d: a test's init is not the box's clock: it says so once,
	 * and holds CAP_SYS_TIME (bit 25) in none of its five sets -- the
	 * control: this process, its parent, holds it, so the monitor
	 * dropped it.
	 */
	row();
	(void)wait_re(RE_DEVRUN, 0, 5000);
	ok = e2e_caps(V.r->mon, caps) == 0;
	mon_caps_ok = ok;
	for (i = 0; ok && i < 5; i++)
		if ((caps[i] >> CAP_SYS_TIME & 1) != 0)
			ok = 0;
	ok2 = e2e_caps(getpid(), own) == 0 &&
	    (own[1] >> CAP_SYS_TIME & 1) != 0 &&
	    (own[3] >> CAP_SYS_TIME & 1) != 0;
	if (!tally_check(count(RE_DEVRUN, 0) == 1 && ok && ok2,
	    "a test's init applies no time, holds no CAP_SYS_TIME")) {
		tally_detail("five cap sets read: %s; control (this process "
		    "holds it): %s", mon_caps_ok ? "yes" : "no",
		    ok2 ? "yes" : "no");
		for (i = 0; mon_caps_ok && i < 5; i++)
			tally_detail("cap set %d: %016llx", i,
			    (unsigned long long)caps[i]);
		show("time: ", 0, 3);
	}

	for (i = 0; i < 3; i++) {
		const char	*s = i == 0 ? NO : i == 1 ? SW : SW2;

		if (wait_launch(s) != 0) {
			show(s, 0, 3);
			tally_fail("%s did not launch", s);
			tally_skip_note(PLAN_RUN1 - 2, "no sessions to read");
			V.row = PLAN_RUN1;
			wm_stop(&V.r1);
			return;
		}
	}
	vpid = launched(SW, SW_UID, &vpfd);
	v2pid = launched(SW2, SW2_UID, &v2pfd);
	if (vpid == 0 || v2pid == 0 || e2e_ppid(vpid) != V.r->mon ||
	    e2e_comm(V.r->mon, v, sizeof(v)) != 0 || strcmp(v, "swm-wl") != 0) {
		tally_fail("no monitor behind the switch VM");
		tally_skip_note(PLAN_RUN1 - 2, "no monitor");
		V.row = PLAN_RUN1;
		wm_stop(&V.r1);
		return;
	}

	/* The tags: the slot + 1, in the monitor's own words. */
	row();
	if (!tally_check(seen(RE_PORT_SW1, 0) && seen(RE_PORT_SW2, 0) &&
	    !seen(RE_PORT_NONE, 0),
	    "the switch clients take tags 2 and 3 and the tags' addresses"))
		show("net port", 0, 6);

	/* The trunk starts once, and only after a switch port is live. */
	row();
	(void)wait_re(RE_STARTED, 0, 30000);
	tstart = e2e_ms();
	tpid = trunk_pid(&tpfd);
	at = e2e_log_find(L(), RE_PORT_SW1_ANY, 0);
	at2 = e2e_log_find(L(), RE_STARTED, 0);
	if (!tally_check(tpid > 0 && at != -1 && at2 > at &&
	    count(RE_STARTED, 0) == 1,
	    "the monitor starts one trunk, after the first switch port"))
		show("trunk:|launched", 0, 8);

	/* The trunk: the monitor's child, -T, -f, its own uid, no NIC. */
	row();
	{
		uid_t	u[4];
		gid_t	g[4];

		ok = tpid > 0 && e2e_ppid(tpid) == V.r->mon &&
		    e2e_comm(tpid, v, sizeof(v)) == 0 &&
		    strcmp(v, "swm-vmm") == 0 && e2e_ids(tpid, u, g) == 0 &&
		    u[0] == TRUNK_UID && u[1] == TRUNK_UID &&
		    u[2] == TRUNK_UID && u[3] == TRUNK_UID &&
		    e2e_arghas(tpid, "-T") && e2e_arghas(tpid, "-f") &&
		    !e2e_arghas(tpid, "-n") && !e2e_arghas(tpid, "-N") &&
		    !e2e_arghas(tpid, "-u");
	}
	if (!tally_check(ok, "the trunk: the monitor's child, -T, -f, uid %d",
	    TRUNK_UID))
		tally_detail("trunk %d ppid %d", (int)tpid,
		    (int)e2e_ppid(tpid));

	/*
	 * The relay says the trunk is ready, and the agent brings up the live
	 * tags, 2 and 3, and no other: no port at boot.
	 */
	row();
	ok = wait_re(RE_READY, 0, 90000) != -1 &&
	    wait_re(RE_UP2, 0, 30000) != -1 && wait_re(RE_UP3, 0, 30000) != -1;
	ntags = 0;
	for (at = e2e_log_find(L(), "net: eth0\\.[0-9]+ up$", 0); at != -1;
	    at = e2e_log_find(L(), "net: eth0\\.[0-9]+ up$", (size_t)at + 1)) {
		const char	*q;
		int		 tag, j, dup = 0;

		e2e_log_line(L(), at, line, sizeof(line));
		if ((q = strstr(line, "net: eth0.")) == NULL)
			continue;
		tag = atoi(q + 10);
		for (j = 0; j < ntags; j++)
			if (tags[j] == tag)
				dup = 1;
		if (!dup && ntags < 64)
			tags[ntags++] = tag;
	}
	ok = ok && ntags == 2 && ((tags[0] == 2 && tags[1] == 3) ||
	    (tags[0] == 3 && tags[1] == 2));
	if (tally_check(ok,
	    "the trunk ready; the agent brings up tags 2 and 3 alone"))
		timing("trunk start to both ports up", e2e_ms() - tstart, 0,
		    100);
	else
		show("net:|trunk", 0, 8);

	/* Each client's ip= is its tag's plan, and its kernel took it. */
	row();
	v[0] = '\0';
	(void)e2e_argafter(vpid, "-N", v, sizeof(v));
	if (!tally_check(strcmp(v, "100.64.0.10::100.64.0.9:255.255.255.252:::"
	    "off:100.64.0.9") == 0 && seen(RE_IPADDR1, 0),
	    "the first client boots at its tag's address, gateway "
	    "100.64.0.9"))
		tally_detail("-N %s", v);
	row();
	v[0] = '\0';
	(void)e2e_argafter(v2pid, "-N", v, sizeof(v));
	if (!tally_check(strcmp(v, "100.64.0.14::100.64.0.13:255.255.255.252:"
	    "::off:100.64.0.13") == 0 && seen(RE_IPADDR2, 0),
	    "the second client boots at its tag's address, gateway "
	    "100.64.0.13"))
		tally_detail("-N %s", v);

	/* Each port's switch end: the monitor and the trunk, no one else. */
	row();
	peer1 = e2e_unix_peer(argfd_ino(vpid, "-n"));
	peer2 = e2e_unix_peer(argfd_ino(v2pid, "-n"));
	if (!tally_check(peer1 != 0 && peer2 != 0 &&
	    pair(peer1, V.r->mon, tpid) && pair(peer2, V.r->mon, tpid),
	    "each port's switch end: the monitor and the trunk, no other")) {
		say_holders("first port", peer1);
		say_holders("second port", peer2);
	}

	/*
	 * The control pair: the trunk's end the trunk's alone, the monitor's
	 * end the monitor's alone; and the trunk holds four sockets: its
	 * control end, its bus and the two ports -- its uplink is no socket,
	 * but the NIC whole (uplink_given).
	 */
	row();
	ctlv = argfd_ino(tpid, "-T");
	ctlm = e2e_unix_peer(ctlv);
	busv = argfd_ino(tpid, "-f");
	busc = e2e_unix_peer(busv);
	s_want[0] = ctlv;
	s_want[1] = busv;
	s_want[2] = peer1;
	s_want[3] = peer2;
	n = e2e_sockets(tpid, s_got, 16);
	ok = n == 4;
	for (i = 0; ok && i < 4; i++) {
		int	j, hit = 0;

		for (j = 0; j < 4; j++)
			if (s_got[j] == s_want[i])
				hit++;
		/* Each wanted once, so a leaked dup fails: n is 4. */
		if (hit == 0)
			ok = 0;
	}
	if (!tally_check(ctlv != 0 && ctlm != 0 && alone(ctlv, tpid) &&
	    alone(ctlm, V.r->mon) && ok,
	    "the control pair, one end a process; the trunk's sockets")) {
		say_holders("trunk end", ctlv);
		say_holders("monitor end", ctlm);
		tally_detail("the trunk holds %d sockets", n);
	}

	/*
	 * The trunk's bus: its end the trunk's alone, the compositor's end
	 * the compositor's alone -- the monitor handed it over, no copy.
	 */
	row();
	comp = compositor();
	if (!tally_check(busv != 0 && busc != 0 && comp > 0 &&
	    alone(busv, tpid) && alone(busc, comp),
	    "the trunk's bus: the compositor's end its alone, no copy")) {
		say_holders("trunk end", busv);
		say_holders("compositor end", busc);
		tally_detail("compositor %d", (int)comp);
	}

	/*
	 * Not dumpable: a process of the trunk's ids, or of a client's, can
	 * neither ptrace nor read its VMM (EACCES, while it lives), though
	 * it can read a process of its own that is dumpable (the control).
	 */
	row();
	{
		/* Alive by their pidfds, before and after: no pid reused. */
		int	live = e2e_pidfd_wait(tpfd, 0) != 0 &&
		    e2e_pidfd_wait(vpfd, 0) != 0;
		int	idt = e2e_ids_are(tpid, TRUNK_UID);
		int	idv = e2e_ids_are(vpid, SW_UID);
		int	ct = e2e_peer_reads(TRUNK_UID, TRUNK_UID);
		int	cv = e2e_peer_reads(SW_UID, SW_UID);
		int	rt = e2e_uid_reads(tpid, TRUNK_UID, TRUNK_UID);
		int	rv = e2e_uid_reads(vpid, SW_UID, SW_UID);

		if (!tally_check(tpid > 0 && vpid > 0 && idt && idv &&
		    ct == 1 && cv == 1 && rt == 0 && rv == 0 && live &&
		    e2e_pidfd_wait(tpfd, 0) != 0 &&
		    e2e_pidfd_wait(vpfd, 0) != 0,
		    "the trunk and a client VMM are not dumpable"))
			tally_detail("ids: trunk %d client %d; a peer of each "
			    "read: %d %d; the VMM read: %d %d (1 read, 0 "
			    "EACCES, -1 other)", idt, idv, ct, cv, rt, rv);
	}

	/*
	 * Jailed: the trunk and a client VMM each in a mount namespace not
	 * the host's, its root holding proc and nothing else.  The trunk is a
	 * different launch shape -- no share, its uplink -- so both.
	 */
	row();
	{
		int	jt = vmm_jailed(tpid), jv = vmm_jailed(vpid);

		if (!tally_check(jt == 1 && jv == 1,
		    "the trunk and a client VMM each in an empty root of its "
		    "own"))
			tally_detail("jailed: trunk %d client %d (1 yes, 0 no, "
			    "-1 unreadable)", jt, jv);
	}

	/*
	 * The probe, in the first client, once the net VM holds its lease:
	 * the NAT is the path out, and the path the probe's T rows stand on.
	 */
	(void)wait_re(RE_LEASE, 0, 60000);
	row();
	if (probe_in_client("1", "p", RE_PROBE_F, SW, line, sizeof(line),
	    &w) == 0) {
		if (!tally_check(e2e_match(RE_F_NAT, line) && w.nat >= 1,
		    "the first client reaches the host past the uplink (NAT)"))
			tally_detail("%s; SYNs to it on the wire: %d", line,
			    w.nat);
		row();
		if (!tally_check(e2e_match(RE_F_GWS, line), "the net VM "
		    "answers a client at no gateway, its own or another's"))
			tally_detail("%s", line);
		row();
		if (!tally_check(e2e_match(RE_F_X, line),
		    "the first client does not reach the second"))
			tally_detail("%s", line);
		row();
		if (!tally_check(e2e_match(RE_F_LAN, line) && w.lan == 0,
		    "the first client does not reach the LAN's server "
		    "(RFC 1918)"))
			tally_detail("%s; SYNs to it on the wire: %d", line,
			    w.lan);
	} else {
		show("spawn|swmprobe", 0, 3);
		tally_fail("the probe never ran in the first client");
		tally_skip_note(3, "no probe line");
		V.row += 3;
	}

	/* A MAC a port: each client's its plan's, the trunk's its own. */
	row();
	if (!tally_check(seen(RE_MAC1, 0) && seen(RE_MAC2, 0) &&
	    seen(RE_MACT, 0), "each client's MAC is its plan's; the trunk's "
	    "its own"))
		show("net: mac", 0, 6);

	/*
	 * Its mirror, in the second client: the positive control -- the
	 * second is up and reaches past the uplink, so the first's x=T124 is
	 * the firewall's doing -- and it reaches neither its gateway nor
	 * the first.
	 */
	row();
	if (probe_in_client("3", "q", RE_PROBE2_F, SW2, line, sizeof(line),
	    &w) == 0) {
		if (!tally_check(e2e_match(RE_F_NAT, line) && w.nat >= 1,
		    "the second client reaches the host past the uplink "
		    "(NAT)"))
			tally_detail("%s; SYNs to the host on the wire: %d",
			    line, w.nat);
		row();
		if (!tally_check(e2e_match(RE_F_GWX, line),
		    "the second client reaches neither its gateway nor the "
		    "first"))
			tally_detail("%s", line);
	} else {
		show("spawn|swmprob2", 0, 3);
		tally_fail("the probe never ran in the second client");
		tally_skip_note(1, "no probe line");
		V.row += 1;
	}

	/* For the record: the round trip, and what the trunk costs. */
	if (run_in_client("1", "r", RE_RTT_F, SW, line, sizeof(line)) == 0) {
		const char	*q = strstr(line, "swmrtt ");

		printf("    measured: 1000 connects past the uplink, us min "
		    "avg p99 max: %s\n", q ? q + 7 : "?");
	}
	{
		char	peak[64] = "?", rss[64] = "?";
		int	fd;
		ssize_t	r;

		if ((fd = open(CG_ROOT "/net.trunk/memory.peak",
		    O_RDONLY | O_CLOEXEC)) != -1) {
			r = read(fd, peak, sizeof(peak) - 1);
			peak[r > 0 ? r : 0] = '\0';
			peak[strcspn(peak, "\n")] = '\0';
			(void)close(fd);
		}
		{
			char	path[64];
			FILE	*f;

			(void)snprintf(path, sizeof(path), "/proc/%d/status",
			    (int)tpid);
			if ((f = fopen(path, "re")) != NULL) {
				while (fgets(line, sizeof(line), f) != NULL)
					if (strncmp(line, "VmRSS:", 6) == 0) {
						(void)sscanf(line + 6,
						    " %63[^\n]", rss);
						break;
					}
				(void)fclose(f);
			}
		}
		printf("    measured: trunk memory.peak %s bytes, %s "
		    "resident\n", peak, rss);
	}

	/* The role word: the trunk's guest was told, a client's was not. */
	row();
	if (!tally_check(seen(RE_CMD_TRUNK, 0) &&
	    count(RE_CMD_ROLE, 0) == 1,
	    "only the trunk's command line carries swm_net=trunk"))
		show(RE_CMDLINE, 0, 6);

	/*
	 * The uplink (3a, 3b): the box's NIC, which the dom0 holds, given
	 * whole to the trunk; the net VM holds a lease on it; the lease is
	 * present on the LAN with the link's own MAC, and it is the net VM
	 * that answers ARP -- stopped, it is silent; ...
	 */
	row();
	if (!tally_check(seen(RE_GIVEN, 0) && uplink_given(tpid, &uw),
	    "the uplink, the box's NIC, given whole to the trunk alone")) {
		tally_detail("%s", uw != NULL ? uw : "no given-whole line");
		show("given whole|trunk:", 0, 6);
	}
	row();
	if (!tally_check(wait_re(RE_LEASE, 0, 60000) != -1,
	    "the net VM holds a lease on its uplink from the LAN's server")) {
		show("dhcp", 0, 5);
		e2e_log_show(&V.srv.log, ".", 0, 10);
	}
	row();
	tally_check(lease_present(),
	    "the lease is present on the LAN with the link's own MAC");
	row();
	(void)e2e_signal(tpfd, SIGSTOP);
	up = lease_present();
	(void)e2e_signal(tpfd, SIGCONT);
	if (!tally_check(!up && lease_present(),
	    "the trunk stopped, the lease is silent: the net VM answers"))
		tally_detail("stopped: answered %s", up ? "yes" : "no");
	row();
	m = e2e_log_end(&V.bulk.log);
	ok = run_in_client("1", "u", RE_BULK_F, SW, line, sizeof(line)) == 0 &&
	    e2e_match(RE_F_BULK, line) &&
	    e2e_log_find(&V.bulk.log, RE_BULK_SENT, m) != -1;
	if (!tally_check(ok, "8 MiB past the uplink counted exactly; its host "
	    "saw the lease")) {
		tally_detail("%s", line);
		e2e_log_show(&V.bulk.log, ".", m, 2);
	}

	/*
	 * The clients' resolver: the config's net_dns, over the lease's
	 * -- the monitor hands it to the trunk's VMM, which puts it on the
	 * net VM's command line -- and the client's resolv.conf is its
	 * gateway.
	 */
	row();
	ok = 0;
	if (wait_re(RE_DNS_NET, 0, 10000) != -1)
		for (at = e2e_log_find(L(), RE_CMD_TRUNK, 0); at != -1 && !ok;
		    at = e2e_log_find(L(), RE_CMD_TRUNK, (size_t)at + 1)) {
			e2e_log_line(L(), at, line, sizeof(line));
			ok = e2e_match(RE_CMD_DNS, line);
		}
	if (!tally_check(ok && seen(RE_RESOLV1, 0), "net_dns reaches the net "
	    "VM, over the lease's; a client's is its gateway"))
		show("net: dns|resolv:|swm_dns", 0, 4);
	row();
	ok = run_in_client("1", "d", RE_DNS_F, SW, line, sizeof(line)) == 0 &&
	    e2e_match(RE_F_DNS1, line) &&
	    e2e_log_find(&V.dns.log, RE_DNS_SEEN, 0) != -1;
	if (!tally_check(ok, "a client resolves through its gateway; the LAN's "
	    "resolver saw the lease")) {
		tally_detail("%s", line);
		e2e_log_show(&V.dns.log, ".", 0, 3);
	}
	/*
	 * The second client's resolv.conf is that link: its PID 1 made the
	 * gateway's file where the link points, and it resolves there.
	 */
	row();
	ok = seen(RE_RESOLV2, 0) &&
	    run_in_client("3", "d", RE_DNS_F, SW2, line, sizeof(line)) == 0 &&
	    e2e_match(RE_F_DNS2, line);
	if (!tally_check(ok, "a client's resolv.conf a link: its gateway's "
	    "file made where it points")) {
		show("resolv:", 0, 3);
		tally_detail("%s", line);
	}
	/*
	 * A LAN host that routes through the lease reaches no gateway and no
	 * client: each connect times out (T124); a refusal or an unreachable
	 * is a failure.
	 */
	row();
	{
		int	g = 'E', c = 'E';

		if (e2e_ns_enter(V.uns) == 0) {
			(void)e2e_route(CGNAT, CGNAT_MASK, LEASE, 1);
			g = e2e_connect(PLAN_ADDR(2, 1), 9, 3000);
			c = e2e_connect(PLAN_ADDR(2, 2), 9, 3000);
			(void)e2e_route(CGNAT, CGNAT_MASK, LEASE, 0);
			(void)e2e_ns_enter(V.base);
		}
		if (!tally_check(g == 'T' && c == 'T' && lease_present(),
		    "a LAN host routing through the lease reaches no gateway, "
		    "no client"))
			tally_detail("gateway: %c client: %c", g, c);
	}
	row();
	if (!tally_check((n = uplink_group_held()) == 0,
	    "the uplink's group: no copy in the monitor, none in the trunk"))
		tally_detail("held by %d (-1: not read)", n);

	/*
	 * The net VM's conntrack table at its full count: 57344
	 * entries of some 384 bytes, NET_NAT_CAP tuples of 96 in each of 32
	 * clients' counts, 16384 buckets of 8 -- in half the memory its PID 1
	 * says it has; and the table PID 1 wrote is that size, TIME_WAIT at
	 * most 30 s.
	 */
	row();
	need = (57344LL * 384 + 32LL * 1024 * 96 + 16384LL * 8) / 1024;
	e2e_log_line(L(), e2e_log_find(L(), RE_MEMORY, 0), line, sizeof(line));
	{
		const char	*q = strstr(line, "net: memory available ");

		if (q != NULL)
			(void)sscanf(q, "net: memory available %lld kB; "
			    "conntrack max %lld, buckets %lld, time_wait %lld",
			    &kb, &mx, &bk, &tw);
	}
	if (tally_check(kb >= 0 && kb / 2 >= need && mx >= 57344 &&
	    bk == 16384 && tw >= 0 && tw <= 30,
	    "the net VM's full conntrack table fits in half its free memory"))
		printf("    measured: %lld kB of %lld kB available\n", need,
		    kb);
	else
		tally_detail("%lld kB of %lld kB, max %lld, buckets %lld, "
		    "time_wait %lld", need, kb, mx, bk, tw);

	/*
	 * The net VM's time: swm-ntp on net_ntp's server, never the
	 * lease's; its 181 s step reaches dom0 as one STEP, taken and not
	 * applied; each OFFSET after, 181 s off a dom0 that never moved,
	 * clamped to its budget.  The first comes some five minutes after
	 * the step; the row waits eight.
	 */
	row();
	ok = 0;
	if (wait_re(RE_NTP_NET, 0, 30000) != -1)
		for (at = e2e_log_find(L(), RE_CMD_TRUNK, 0); at != -1 && !ok;
		    at = e2e_log_find(L(), RE_CMD_TRUNK, (size_t)at + 1)) {
			e2e_log_line(L(), at, line, sizeof(line));
			ok = e2e_match(RE_CMD_NTP, line);
		}
	if (!tally_check(ok && e2e_log_find(&V.ntpcp.log, RE_NTP_ASKED, 0) !=
	    -1, "net_ntp reaches the net VM, over the lease's; its ntpd asks "
	    "it")) {
		show("net: ntp|swm-ntp|swm_ntp", 0, 4);
		e2e_log_show(&V.ntpcp.log, ".", 0, 2);
	}
	row();
	step = 0;
	if (wait_re(RE_STEP_DEV, 0, 90000) != -1) {
		e2e_log_line(L(), e2e_log_find(L(), RE_STEP_DEV, 0), line,
		    sizeof(line));
		(void)field_after(line, "time: step of ", &step);
	}
	if (!tally_check(step > 180500000000LL && step < 181500000000LL &&
	    count(RE_STEP_TAKEN, 0) == 1 && count(RE_STEP_REFUSED, 0) == 0,
	    "the net VM's 181 s step reaches dom0 as one STEP, taken, not "
	    "applied"))
		show("time: |ntp|clock|peer |NET_TIME|pledge", 0, 20);
	row();
	if (!tally_check(wait_re(RE_OFF_CLAMP, 0, 480000) != -1 &&
	    count(RE_OFF_WHOLE, 0) == 0, "each OFFSET after, 181 s off a dom0 "
	    "that never moved, is taken clamped to its budget"))
		show("time: |ntp|clock|peer |NET_TIME|signal", 0, 20);

	/*
	 * A bad lease, then none, on a trunk started anew for them -- the
	 * ports replayed, its engine's first: the server hands out a router
	 * off its subnet, and PID 1 refuses each record and applies nothing,
	 * and the trunk lives.  Then no server at all: the engine looks on past
	 * the minute the old one gave up at -- it says "no offer", none exits
	 * -- and the lease comes once a server answers, the trunk the same.
	 */
	row();
	(void)dhcp_start("badrouter", V.ups);
	m_kill = m = mark();
	(void)e2e_signal(tpfd, SIGKILL);
	(void)close(tpfd);
	tpfd = -1;
	(void)wait_re(RE_STARTED, m, 30000);
	tpid = trunk_pid(&tpfd);
	ctlm = e2e_unix_peer(argfd_ino(tpid, "-T"));
	ok = wait_re(RE_REFUSED, m, 90000) != -1 && !lease_present() &&
	    tpid > 0 && trunk_pid(NULL) == tpid && !e2e_exited(tpid) &&
	    wait_re(RE_NTP_NONE, m, 10000) != -1;
	if (!tally_check(ok, "a lease whose router is off its subnet: refused, "
	    "none applied; no lease, no time servers"))
		show("dhcp", m, 4);
	row();
	srv_stop(&V.srv);
	m2 = mark();
	ok = wait_re(RE_NOOFFER, m2, 80000) != -1 &&
	    count(RE_ENGINE_EXIT, m2) == 0 && dhcp_start("ok", V.ups) == 0 &&
	    wait_re(RE_LEASE_ANY, m2, 60000) != -1 && lease_present() &&
	    trunk_pid(NULL) == tpid && !e2e_exited(tpid);
	if (!tally_check(ok, "no server: one engine looks on past a minute, "
	    "says no offer; then a lease"))
		show("dhcp", m2, 6);
	(void)wait_re(RE_UP3, m, 30000);
	/*
	 * The trunk started anew and leased again: net_ntp's server again,
	 * the monitor having carried it to the new net VM.
	 */
	row();
	if (!tally_check(wait_re(RE_NTP_NET, m, 60000) != -1,
	    "a trunk started anew runs swm-ntp on net_ntp's server again"))
		show("net: ntp", m, 4);

	/*
	 * The second client dies: its port's DEL goes to the agent, whose
	 * DROPPED frees the slot -- then the control DEL, and no process
	 * holds its switch end, within ten seconds -- in that order.
	 */
	row();
	t = e2e_ms();
	(void)e2e_signal(v2pfd, SIGKILL);
	for (i = 0; i < 100 && !held_by_none(peer2); i++)
		e2e_sleep(100);
	if (tally_check(peer2 != 0 && held_by_none(peer2),
	    "a released port: no process holds its switch end"))
		timing("a release to its slot free", e2e_ms() - t, 10000, 100);
	else
		say_holders("second port", peer2);
	row();
	at = e2e_log_find(L(), RE_HELD3, 0);
	at2 = e2e_log_find(L(), RE_DROPPED3, 0);
	if (!tally_check(at != -1 && at2 > at && seen(RE_DOWN3, 0),
	    "the release: held, the agent's DROPPED, then the control DEL"))
		show("trunk: tag|eth0\\.3", 0, 8);
	/*
	 * The tag's conntrack is flushed after its device is gone, both
	 * by PID 1, which then answers the agent: PID 1's flush line, then
	 * the agent's "down", one wire, in order.
	 */
	row();
	at = e2e_log_find(L(), RE_FLUSH3, 0);
	at2 = e2e_log_find(L(), RE_DOWN3, 0);
	if (!tally_check(at != -1 && at2 != -1 && at2 > at,
	    "the release: its conntrack flushed, then the agent's down"))
		show("trunk: tag 3|eth0\\.3|tag 3: its", 0, 8);
	row();
	ok = probe_in_client("1", "p", RE_PROBE_F, SW, line, sizeof(line),
	    &w) == 0 && e2e_match(RE_F_NAT, line) && w.nat >= 1;
	if (!tally_check(ok, "after the release the first client still reaches "
	    "past the uplink"))
		tally_detail("%s; SYNs to the host on the wire: %d", line,
		    w.nat);

	/*
	 * The trunk killed: the monitor starts another, which takes the live
	 * port -- the same switch end -- again; the old control end is gone.
	 */
	row();
	m3 = mark();
	t = e2e_ms();
	(void)e2e_signal(tpfd, SIGKILL);
	(void)close(tpfd);
	tpfd = -1;
	(void)wait_re(RE_STARTED, m3, 30000);
	tpid2 = trunk_pid(&tpfd2);
	if (wait_re(RE_UP2, m3, 90000) != -1)
		timing("trunk killed to its port up again", e2e_ms() - t, 0,
		    100);
	if (!tally_check(tpid2 > 0 && tpid2 != tpid &&
	    seen(RE_KILLED9, m3) && pair(peer1, V.r->mon, tpid2) &&
	    ctlm != 0 && held_by_none(ctlm),
	    "a new trunk takes the live port again; the old end is closed")) {
		show("trunk:", m3, 6);
		say_holders("first port", peer1);
		say_holders("old control", ctlm);
	}
	/* The NIC given whole again, to the new trunk. */
	row();
	if (!tally_check(uplink_given(tpid2, &uw) &&
	    wait_re(RE_LEASE_ANY, m3, 60000) != -1 && lease_present(),
	    "the new trunk: the NIC whole again, and a lease again")) {
		tally_detail("%s", uw != NULL ? uw : "the NIC given; no lease");
		show("dhcp", m3, 4);
	}

	/*
	 * The plan replayed: after the restart the agent brings up the live
	 * tag, 2, and not the released one.
	 */
	row();
	at = -1;
	for (at2 = e2e_log_find(L(), RE_STARTED, 0); at2 != -1;
	    at2 = e2e_log_find(L(), RE_STARTED, (size_t)at2 + 1))
		at = at2;
	if (!tally_check(at != -1 && seen(RE_UP2, (size_t)at) &&
	    !seen(RE_UP3, (size_t)at),
	    "after the restart the agent brings up the live tag alone"))
		show("net:", at == -1 ? 0 : (size_t)at, 8);

	/*
	 * The new control pair, one end a process; the new trunk holds its
	 * control end, its bus and the live port, and not the released port.
	 */
	row();
	ctlv2 = argfd_ino(tpid2, "-T");
	ctlm2 = e2e_unix_peer(ctlv2);
	busv2 = argfd_ino(tpid2, "-f");
	s_want[0] = ctlv2;
	s_want[1] = busv2;
	s_want[2] = peer1;
	n = e2e_sockets(tpid2, s_got, 16);
	ok = n == 3;
	for (i = 0; ok && i < 3; i++) {
		int	j, hit = 0;

		for (j = 0; j < 3; j++)
			if (s_got[j] == s_want[i])
				hit++;
		if (hit == 0)
			ok = 0;
	}
	if (!tally_check(ctlv2 != 0 && ctlm2 != 0 && alone(ctlv2, tpid2) &&
	    alone(ctlm2, V.r->mon) && ok,
	    "the new trunk: its own control pair and the live port only")) {
		say_holders("trunk end", ctlv2);
		say_holders("monitor end", ctlm2);
		tally_detail("the trunk holds %d sockets", n);
	}
	row();
	ok = probe_in_client("1", "p", RE_PROBE_F, SW, line, sizeof(line),
	    &w) == 0 && e2e_match(RE_F_NAT, line) && w.nat >= 1;
	if (!tally_check(ok, "the client reaches past the uplink through the "
	    "new trunk"))
		tally_detail("%s; SYNs to the host on the wire: %d", line,
		    w.nat);
	/* The agent took nothing but the plan. */
	row();
	if (!tally_check(seen(RE_UP2, 0) && !seen(RE_AGENT_DROP, 0),
	    "the agent was sent the port plan and nothing else"))
		show(RE_AGENT_DROP, 0, 4);

	/*
	 * The drain before the judge: a DROPPED that waits in the channel
	 * while the monitor cannot read it counts once it can, however late.
	 * The trunk stopped, the first client released: its DEL goes; the
	 * monitor stopped, the trunk let go: the agent's DROPPED queues; past
	 * NET_TRUNK_RELAY_MS the monitor let go reads it before it judges,
	 * frees the slot, and the trunk lives.  About two minutes.
	 */
	row();
	m4 = mark();
	(void)e2e_signal(tpfd2, SIGSTOP);
	(void)e2e_signal(vpfd, SIGKILL);
	ok = wait_re(RE_HELD2, 0, 10000) != -1;
	e2e_sleep(1000);
	if (!tally_check(ok && pair(peer1, V.r->mon, tpid2),
	    "the trunk stopped: the released slot is held, its end kept"))
		say_holders("first port", peer1);
	row();
	(void)e2e_signal(V.r->wmpfd, SIGSTOP);
	(void)e2e_signal(tpfd2, SIGCONT);
	down = wait_re(RE_DOWN2, m4, 10000) != -1;
	e2e_sleep(125000);		/* NET_TRUNK_RELAY_MS and a margin */
	stop_check();
	(void)e2e_signal(V.r->wmpfd, SIGCONT);
	for (i = 0; i < 100 && !held_by_none(peer1); i++)
		e2e_sleep(100);
	(void)snprintf(want, sizeof(want), "%d", (int)trunk_logpid());
	(void)re_f(re, sizeof(re), RE_NOREPLY_ANY_F, want);
	if (!tally_check(down && seen(RE_DROPPED2, 0) && peer1 != 0 &&
	    held_by_none(peer1) &&
	    !e2e_exited(tpid2) && !seen(re, 0),
	    "a DROPPED read late is read before the deadline is judged")) {
		tally_detail("the agent's DEL seen with the monitor stopped: "
		    "%s", down ? "yes" : "no");
		show("trunk:", m4, 4);
	}

	/*
	 * The monitor ends, and the trunk with it: reaped by the monitor, its
	 * NIC back to the hold, said (the dom0 is its PID namespace's init,
	 * so the kernel ends whatever it leaves: only its line tells), no
	 * process of its uid, no cgroup left.
	 */
	row();
	m4 = mark();
	wm_stop(V.r);
	{
		pid_t	procs[8];

		n = e2e_uid_procs(TRUNK_UID, procs, 8);
		if (!tally_check(e2e_exited(V.r->mon) && e2e_exited(tpid2) &&
		    seen(RE_NIC_BACK, m4) && n == 0 &&
		    wait_released("net.trunk") == 0,
		    "the monitor gone, the trunk ended by it: no uid %d, no "
		    "cgroup", TRUNK_UID))
			tally_detail("monitor exited: %s; its NIC back "
			    "said: %s; uid %d: %d processes",
			    e2e_exited(V.r->mon) ? "yes" : "no",
			    seen(RE_NIC_BACK, m4) ? "yes" : "no", TRUNK_UID,
			    n);
	}
	if (tpfd2 != -1)
		(void)close(tpfd2);
	if (vpfd != -1)
		(void)close(vpfd);
	if (v2pfd != -1)
		(void)close(v2pfd);
	V.r1.mark_kill = m_kill;
}

/*
 * Run 2: the dom0 booted again, PID 1 as the box's next boot: one switch
 * client, the NIC given whole to its trunk again, then the relay's
 * deadline -- the trunk stopped, its slot held, no DROPPED, killed and
 * the slot freed: rows 51-54.  The uplink in a netns of its own with no
 * server, so no lease, and the lease's time server is asked by no one.
 */
static int
run2(void)
{
	const char	*uw = NULL;
	char		 re[256], pidbuf[32];
	char		 ups[IFNAMSIZ];
	FILE		*f;
	pid_t		 vpid = 0, tpid3 = 0, mon;
	unsigned long	 peer3 = 0;
	int		 vpfd = -1, tpfd = -1, i, ok, uns, uns2;

	/*
	 * The uplink's far end, the servers' NIC, in a netns of its own with
	 * no server, so the first run's servers, the time server the row
	 * below reads among them, stay as they are and none is reached.
	 */
	lname(ups, 'm');
	uns = V.uns;
	V.uns = e2e_ns_new();
	ok = V.uns != -1 && uplink_wire(ups, 0) == 0;
	uns2 = V.uns;
	V.uns = uns;
	if (!ok || (f = conf_open("swm-boot2.conf")) == NULL) {
		uplink_ns_close(uns2);
		tally_fail("the second boot's uplink or config");
		tally_skip_note(PLAN_RUN2 - 1 + 1, "no second boot; nor 4a's "
		    "second");
		V.row += PLAN_RUN2;
		return (0);
	}
	conf_head(f);
	conf_session(f, SW, "guest", SW_UID);
	fprintf(f, "workspace_session[1]\t= %s\n", SW);
	fprintf(f, "session_default\t\t= %s\n", SW);
	fprintf(f, "net_uplink\t\t= auto\n");
	(void)fclose(f);
	(void)wait_released(SW);
	if (wm_start(&V.r2, "wm-boot2.log") != 0) {
		tally_fail("the dom0 did not start again");
		uplink_ns_close(uns2);
		tally_skip_note(PLAN_RUN2 - 1 + 1, "no second boot; nor 4a's "
		    "second");
		V.row += PLAN_RUN2;
		return (0);
	}
	(void)wm_display(&V.r2);
	if (V.r2.mon != 0 && wait_launch(SW) == 0)
		vpid = launched(SW, SW_UID, &vpfd);
	mon = vpid > 0 ? e2e_ppid(vpid) : 0;
	(void)wait_re(RE_STARTED, 0, 30000);
	tpid3 = trunk_pid(&tpfd);
	/*
	 * Running means it took its port: the VMM takes an ADD only past
	 * its stdio check.  Thirty seconds for the port's end to be the
	 * monitor's and the trunk's.
	 */
	if (vpid > 0)
		peer3 = e2e_unix_peer(argfd_ino(vpid, "-n"));
	for (i = 0; i < 300 && peer3 != 0 && tpid3 > 0 &&
	    !pair(peer3, V.r2.mon, tpid3); i++)
		e2e_sleep(100);
	row();
	if (!tally_check(tpid3 > 0 && peer3 != 0 && mon == V.r2.mon &&
	    pair(peer3, V.r2.mon, tpid3) && !seen(RE_TRUNK_END, 0) &&
	    uplink_given(tpid3, &uw),
	    "the dom0 booted again: a trunk, the NIC whole, its port")) {
		tally_detail("%s", uw != NULL ? uw : "the NIC given");
		show("trunk:|given whole", 0, 5);
	}
	if (wait_re(RE_READY, 0, 90000) == -1)
		printf("    no trunk said ready: the rows below may fail for "
		    "it\n");
	/*
	 * The relay's deadline: the trunk stopped, the client released.  Its
	 * slot is held, its switch end still the monitor's and the trunk's,
	 * with no DROPPED to free it; past NET_TRUNK_RELAY_MS the monitor
	 * kills the trunk and says why, and the reap frees the slot.
	 */
	row();
	V.r2.mark_kill = mark();
	(void)e2e_signal(tpfd, SIGSTOP);
	(void)e2e_signal(vpfd, SIGKILL);
	ok = wait_re(RE_HELD1, 0, 10000) != -1;
	e2e_sleep(1000);
	if (!tally_check(ok && pair(peer3, V.r2.mon, tpid3),
	    "the trunk stopped: the released slot is held, its end kept"))
		say_holders("port", peer3);
	row();
	for (i = 0; i < 1500 && !held_by_none(peer3); i++) {
		stop_check();
		e2e_sleep(100);
	}
	(void)snprintf(pidbuf, sizeof(pidbuf), "%d", (int)trunk_logpid());
	if (!tally_check(seen(re_f(re, sizeof(re), RE_NOREPLY_F, pidbuf), 0) &&
	    held_by_none(peer3) && e2e_exited(tpid3),
	    "no DROPPED by the relay's deadline: killed, said, slot freed")) {
		show("trunk:", 0, 4);
		say_holders("port", peer3);
	}
	/*
	 * The lease's time server, up the whole run, asked by no one:
	 * net_ntp's alone was, through every trunk.
	 */
	row();
	if (!tally_check(e2e_log_find(&V.ntpp.log, RE_NTP_ON, 0) != -1 &&
	    V.ntpp.pid > 0 && e2e_pidfd_wait(V.ntpp.pfd, 0) != 0 &&
	    e2e_log_find(&V.ntpp.log, RE_NTP_ANY, 0) == -1,
	    "the lease's time server, up all run, was asked by no one"))
		e2e_log_show(&V.ntpp.log, ".", 0, 3);

	wm_stop(&V.r2);
	if (tpfd != -1)
		(void)close(tpfd);
	if (vpfd != -1)
		(void)close(vpfd);
	uplink_ns_close(uns2);
	return (1);
}

/*
 * 4a, read from the kept logs where their legs marked them: the trunk
 * killed by the test (run 1, twice) raises ALERT_NET_KILLED; the relay's
 * deadline (run 2) ALERT_NET_KILL.
 */
static void
rows4a(int run2_ran)
{
	V.r = &V.r1;
	row();
	if (!tally_check(e2e_log_find(&V.r1.log, RE_A_KILLED, V.r1.mark_kill) !=
	    -1, "4a: the trunk killed by a signal raises ALERT_NET_KILLED"))
		e2e_log_show(&V.r1.log, "alert ", V.r1.mark_kill, 6);
	if (!run2_ran)
		return;
	V.r = &V.r2;
	row();
	if (!tally_check(e2e_log_find(&V.r2.log, RE_A_KILL, V.r2.mark_kill) !=
	    -1, "4a: the relay's deadline raises ALERT_NET_KILL"))
		e2e_log_show(&V.r2.log, "alert ", V.r2.mark_kill, 6);
}

/* Sleep until the monotonic ms t, the stop honoured. */
static void
until_ms(long long t)
{
	long long	now;

	while ((now = e2e_ms()) < t) {
		stop_check();
		e2e_sleep(t - now > 200 ? 200 : (int)(t - now));
	}
}

/*
 * Sleep ms, and note when re is first seen past since: *first, if 0,
 * becomes that time (a poll's resolution, 100 ms).
 */
static void
watch(int ms, const char *re, size_t since, long long *first)
{
	long long	end = e2e_ms() + ms;

	while (e2e_ms() < end) {
		stop_check();
		if (*first == 0 && seen(re, since))
			*first = e2e_ms();
		e2e_sleep(100);
	}
	if (*first == 0 && seen(re, since))
		*first = e2e_ms();
}

/* dhcp_serve's reboot REQUESTs past since: their stamps, their count. */
static int
reboot_stamps(size_t since, long long *out, int max)
{
	char		line[512];
	long long	v;
	long		at;
	int		n = 0;

	for (at = e2e_log_find(&V.srv.log, RE_SRV_REBOOT, since); at != -1;
	    at = e2e_log_find(&V.srv.log, RE_SRV_REBOOT, (size_t)at + 1)) {
		e2e_log_line(&V.srv.log, at, line, sizeof(line));
		if (field_after(line, "dhcp_serve: seen ", &v) == 0) {
			if (n < max)
				out[n] = v;
			n++;
		}
	}
	return (n);
}

/* A bulk_serve stamp line's value past since, or -1. */
static long long
bulk_stamp(const char *re, const char *key, size_t since)
{
	char		line[256];
	long long	v = -1;
	long		at;

	if ((at = e2e_log_find(&V.bulk.log, re, since)) == -1)
		return (-1);
	e2e_log_line(&V.bulk.log, at, line, sizeof(line));
	(void)field_after(line, key, &v);
	return (v);
}

/* The net VM's "carrier up again (changes, count)". */
static int
up_again(const char *line, long *changes, long *cnt)
{
	const char	*p = strstr(line, "carrier up again (");

	return (p != NULL && sscanf(p, "carrier up again (%ld, count %ld)",
	    changes, cnt) == 2 ? 0 : -1);
}

/*
 * Run 3, stage 4's own: one switch client, a lease, every limiter fresh;
 * the uplink's carrier, the e1000e's, taken down and up by QEMU's
 * set_link (uplink_link) as a cable pulled and put back: the net VM's
 * edges and INIT-REBOOT: rows 57-63.  Each leg's evidence is read
 * from an offset taken at its start.
 */
static void
run3(void)
{
	char		 ups[IFNAMSIZ];
	char		 re[256], line[1024], l1[512], l2[512];
	char		*bargv[] = { V.bulkd, (char *)"198.51.100.1",
		    (char *)"7000", (char *)"8388608", (char *)"3600",
		    (char *)"hold", NULL };
	FILE		*f;
	long long	 d, u, t_l0 = 0, t_h0 = 0, t_l1 = 0, half;
	long long	 t2 = 0, up_ms[3], st[8], acc, cls, t;
	long		 at, c1, n1, c2, n2;
	size_t		 m, msrv, mbulk, mc, m2, msrv2;
	pid_t		 vpid = 0, tpid = 0;
	int		 vpfd = -1, tpfd = -1, i, n, ok, at50 = -1;

	lname(ups, 'd');
	srv_stop(&V.srv);
	srv_stop(&V.bulk);
	srv_stop(&V.dns);
	srv_stop(&V.ntpp);
	srv_stop(&V.ntpcp);
	uplink_ns_close(V.uns);
	(void)strlcpy(V.ups, ups, sizeof(V.ups));
	ok = (V.uns = e2e_ns_new()) != -1 && uplink_wire(ups, 0) == 0 &&
	    dhcp_start("ok", ups) == 0 &&
	    srv_spawn(&V.bulk, "bulk-s4.log", bargv) == 0 &&
	    (f = conf_open("swm-s4.conf")) != NULL;
	if (ok) {
		conf_head(f);
		conf_session(f, SW, "guest", SW_UID);
		fprintf(f, "workspace_session[1]\t= %s\n", SW);
		fprintf(f, "session_default\t\t= %s\n", SW);
		conf_prog(f, "bulk", BULK_BODY, "u");
		fprintf(f, "net_uplink\t\t= auto\n");
		(void)fclose(f);
		(void)wait_released(SW);
		ok = wm_start(&V.r3, "wm-s4.log") == 0 &&
		    wm_display(&V.r3) == 0 && wait_launch(SW) == 0 &&
		    (vpid = launched(SW, SW_UID, &vpfd)) > 0 &&
		    wait_re(RE_STARTED, 0, 30000) != -1 &&
		    (tpid = trunk_pid(&tpfd)) > 0 &&
		    wait_re(RE_READY, 0, 90000) != -1 &&
		    wait_re(RE_LEASE, 0, 90000) != -1;
	}
	if (!ok) {
		if (V.r == &V.r3)
			show("uplink|trunk|launch|dhcp", 0, 8);
		tally_fail("stage 4's run did not come up: a client, a trunk "
		    "ready, a lease");
		tally_skip_note(PLAN_S4 - 1, "no stage 4 run");
		V.row += PLAN_S4;
		goto out;
	}
	/*
	 * The carrier: the net VM says a change at once, but at most
	 * a line a minute, and none for the boot's carrier: the leg starts
	 * at once, or 62 s after its last line, so the next edge is said at
	 * once.  A flow opened first, half sent,
	 * spans the link's three seconds down: TCP's to hold, the net VM's
	 * lease to hold (INIT-REBOOT, one REQUEST, "the lease holds"), and
	 * the trunk not restarted.
	 */
	for (n = -1, t = e2e_ms() + 180000; e2e_ms() < t; e2e_sleep(100)) {
		stop_check();
		if (count(RE_UP_AGAIN, 0) != n) {
			n = count(RE_UP_AGAIN, 0);
			t_l0 = e2e_ms();
		}
		if (n == 0 || e2e_ms() >= t_l0 + 62000)
			break;
	}
	t_l0 = 0;
	mc = mark();
	msrv = e2e_log_end(&V.srv.log);
	mbulk = e2e_log_end(&V.bulk.log);
	keys("1", "u");
	if (e2e_log_wait(&V.bulk.log, RE_BULK_HALF, mbulk, 30000) == -1)
		printf("    the bulk flow sent no half in 30 s\n");
	m = mark();
	d = e2e_ms();
	if (uplink_link(0) != 0)
		printf("    QMP: the uplink not taken down\n");
	until_ms(d + 3000);
	u = e2e_ms();
	if (uplink_link(1) != 0)
		printf("    QMP: the uplink not put back up\n");
	(void)e2e_signal(V.bulk.pfd, SIGUSR1);
	watch(10000, RE_UP_AGAIN, m, &t_l0);
	if (t_h0 == 0 && wait_re(RE_HOLDS, m, 10000) != -1)
		t_h0 = e2e_ms();
	row();
	if (tally_check(t_l0 != 0 && t_h0 != 0 && count(RE_STARTED, m) == 0,
	    "4c-2: the carrier down and up: the net VM says it up again, "
	    "the lease holds, the trunk not restarted"))
		timing("the carrier up to the net VM's line", t_l0 - u, 0,
		    100);
	else
		show("net: uplink|net: dhcp|trunk:", m, 6);
	row();
	n = reboot_stamps(msrv, st, 8);
	if (!tally_check(n == 1 && st[0] >= u && st[0] <= u + 5000,
	    "4c-2: one INIT-REBOOT REQUEST, after the up edge")) {
		tally_detail("%d reboot REQUESTs; the up at %lld", n, u);
		e2e_log_show(&V.srv.log, "seen", msrv, 6);
	}
	row();
	at = wait_re(re_f(re, sizeof(re), RE_BULK_F, SW), mc, 60000);
	e2e_log_line(L(), at, line, sizeof(line));
	acc = bulk_stamp(RE_BULK_ACC, "bulk_serve: accepted ", mbulk);
	half = bulk_stamp(RE_BULK_HALF, "bulk_serve: half ", mbulk);
	cls = bulk_stamp(RE_BULK_CLOSED, "bulk_serve: closed ", mbulk);
	if (!tally_check(at != -1 && e2e_match(RE_F_BULK, line) &&
	    acc != -1 && half != -1 && cls != -1 && acc <= half &&
	    half < d && d < u && u < cls &&
	    e2e_log_find(&V.bulk.log, RE_BULK_SENT, mbulk) != -1,
	    "4c-2: a flow across the outage: every byte, on the same "
	    "connection")) {
		tally_detail("%s; accepted %lld half %lld down %lld up %lld "
		    "closed %lld", line, acc, half, d, u, cls);
		e2e_log_show(&V.bulk.log, ".", mbulk, 5);
	}

	/*
	 * Three flaps inside a minute, 60 s past the net VM's last line: the
	 * first up edge said at once, the rest owed to the minute's end in
	 * one line whose counts are the first's + 2; one INIT-REBOOT each,
	 * and "the lease holds" once.
	 */
	until_ms((t_l0 != 0 ? t_l0 : u) + 62000);
	m2 = mark();
	msrv2 = e2e_log_end(&V.srv.log);
	for (i = 0; i < 3; i++) {
		(void)uplink_link(0);
		watch(3000, RE_UP_AGAIN, m2, &t_l1);
		up_ms[i] = e2e_ms();
		(void)uplink_link(1);
		watch(6000, RE_UP_AGAIN, m2, &t_l1);
	}
	while (t_l1 != 0 && t2 == 0 && e2e_ms() < t_l1 + 70000) {
		stop_check();
		if (at50 == -1 && e2e_ms() >= t_l1 + 50000)
			at50 = count(RE_UP_AGAIN, m2);
		if (count(RE_UP_AGAIN, m2) >= 2)
			t2 = e2e_ms();
		else
			e2e_sleep(100);
	}
	row();
	if (!tally_check(t_l1 != 0 && at50 == 1,
	    "4c-2: three flaps in a minute: the first edge said, the rest "
	    "held to the minute"))
		show("net: uplink", m2, 6);
	row();
	at = e2e_log_find(L(), RE_UP_AGAIN, m2);
	e2e_log_line(L(), at, l1, sizeof(l1));
	at = at == -1 ? -1 : e2e_log_find(L(), RE_UP_AGAIN, (size_t)at + 1);
	e2e_log_line(L(), at, l2, sizeof(l2));
	ok = up_again(l1, &c1, &n1) == 0 && up_again(l2, &c2, &n2) == 0 &&
	    c2 == c1 + 2 && n2 == n1 + 2;
	if (tally_check(ok && t2 != 0 && t2 - t_l1 >= 58000 &&
	    t2 - t_l1 <= 64000,
	    "4c-2: the minute's end says the two edges it held"))
		timing("the net VM's first flap line to its next", t2 - t_l1,
		    64000, 100);
	else
		tally_detail("'%s' then '%s', %lld ms apart (58000 to 64000 "
		    "wanted; 0: no second)", l1, l2, t2 ? t2 - t_l1 : 0);
	e2e_sleep(3000);
	row();
	if (!tally_check(count(RE_HOLDS, m2) == 1,
	    "4c-2: the lease holds, said once for the flaps"))
		show("net: dhcp", m2, 6);
	row();
	n = reboot_stamps(msrv2, st, 8);
	ok = n == 3;
	for (i = 0; ok && i < 3; i++)
		if (st[i] < up_ms[i] || st[i] > up_ms[i] + 5000)
			ok = 0;
	if (!tally_check(ok,
	    "4c-2: one INIT-REBOOT REQUEST for each up edge")) {
		tally_detail("%d reboot REQUESTs; the ups at %lld %lld %lld",
		    n, up_ms[0], up_ms[1], up_ms[2]);
		e2e_log_show(&V.srv.log, "seen", msrv2, 8);
	}
out:
	if (V.r == &V.r3)
		wm_stop(&V.r3);
	srv_stop(&V.srv);
	srv_stop(&V.bulk);
	if (vpfd != -1)
		(void)close(vpfd);
	if (tpfd != -1)
		(void)close(tpfd);
}

/*
 * Whether L1 has the three e1000e of test_vm_switch_boot.sh's NICS=3:
 * two wired uplinks on the hub and a broken one, whose MAC is no
 * unicast one, so its driver in the net VM takes no netdev.  Then run6
 * alone runs.
 */
static int
nics_mode(void)
{
	char		 path[PATH_MAX], v[16], d[16];
	struct dirent	*e;
	DIR		*dp;
	FILE		*f;
	int		 n = 0;

	if ((dp = opendir("/sys/bus/pci/devices")) == NULL)
		return (0);
	while ((e = readdir(dp)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		v[0] = d[0] = '\0';
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/vendor", e->d_name);
		if ((f = fopen(path, "r")) != NULL) {
			if (fgets(v, sizeof(v), f) == NULL)
				v[0] = '\0';
			(void)fclose(f);
		}
		(void)snprintf(path, sizeof(path),
		    "/sys/bus/pci/devices/%s/device", e->d_name);
		if ((f = fopen(path, "r")) != NULL) {
			if (fgets(d, sizeof(d), f) == NULL)
				d[0] = '\0';
			(void)fclose(f);
		}
		n += strncmp(v, "0x8086", 6) == 0 && strncmp(d, "0x10d3", 6) == 0;
	}
	(void)closedir(dp);
	return (n == 3);
}

/* The place a "trunk: uplink: lease on" line names, "00:ss.f", in out. */
static void
upl_place(const char *line, char *out, size_t len)
{
	const char	*p = strstr(line, " NIC ");

	(void)strlcpy(out, p != NULL ? p + 5 : "", len);
}

/*
 * The hub port of the NIC at place p in the net VM: the VMM puts -A's
 * functions from slot VFIO_SLOT in the order the monitor gave them
 * ("given whole"), and test_vm_switch_boot.sh's NICS=3 puts 01:00.0 on
 * "up", 03:00.0 on "up2".  NULL when it is neither.
 */
static const char *
place_port(const char *p)
{
	char	line[512], want[32];
	long	at = 0;
	int	k;

	for (k = 0; k < 8; k++, at++) {
		if ((at = e2e_log_find(L(), RE_GIVEN_ANY, (size_t)at)) == -1)
			return (NULL);
		e2e_log_line(L(), at, line, sizeof(line));
		(void)snprintf(want, sizeof(want), "00:%02x.0", VFIO_SLOT + k);
		if (strcmp(p, want) != 0)
			continue;
		if (strstr(line, "0000:01:00.0 ") != NULL)
			return ("up");
		if (strstr(line, "0000:03:00.0 ") != NULL)
			return ("up2");
		return (NULL);
	}
	return (NULL);
}

/* NIC port's carrier, its hub port, down or up (QMP set_link). */
static int
port_link(const char *port, int up)
{
	char	args[64];

	(void)snprintf(args, sizeof(args), "{\"name\":\"%s\",\"up\":%s}", port,
	    up ? "true" : "false");
	return (qmp("set_link", args));
}

/*
 * Run 6, NICS=3's alone: the net VM with two wired NICs and a broken
 * one, each given whole.  The uplink on one; its cable out past
 * NET_AGENT_HOLD (5) s, the uplink on the other, a lease there, the
 * lease's NIC another place; the broken NIC stops nothing: one trunk,
 * never restarted.  Rows 1-4 of PLAN_NICS.
 */
static void
run6(void)
{
	char		 ups[IFNAMSIZ], line[512], p1[32], p2[32];
	const char	*port = NULL;
	FILE		*f;
	size_t		 m;
	long long	 d, w = 0, t;
	long		 at;
	pid_t		 vpid = 0, tpid = 0;
	int		 vpfd = -1, tpfd = -1, ok;

	lname(ups, 'n');
	srv_stop(&V.srv);
	srv_stop(&V.bulk);
	srv_stop(&V.dns);
	srv_stop(&V.ntpp);
	srv_stop(&V.ntpcp);
	uplink_ns_close(V.uns);
	(void)strlcpy(V.ups, ups, sizeof(V.ups));
	ok = (V.uns = e2e_ns_new()) != -1 && uplink_wire(ups, 0) == 0 &&
	    dhcp_start("ok", ups) == 0 &&
	    (f = conf_open("swm-nics.conf")) != NULL;
	if (ok) {
		conf_head(f);
		conf_session(f, SW, "guest", SW_UID);
		fprintf(f, "workspace_session[1]\t= %s\n", SW);
		fprintf(f, "session_default\t\t= %s\n", SW);
		fprintf(f, "net_uplink\t\t= auto\n");
		(void)fclose(f);
		ok = wm_start(&V.r3, "wm-nics.log") == 0 &&
		    wm_display(&V.r3) == 0 && wait_launch(SW) == 0 &&
		    (vpid = launched(SW, SW_UID, &vpfd)) > 0 &&
		    wait_re(RE_STARTED, 0, 30000) != -1 &&
		    (tpid = trunk_pid(&tpfd)) > 0 &&
		    wait_re(RE_READY, 0, 90000) != -1 &&
		    wait_re(RE_LEASE_ANY, 0, 90000) != -1;
	}
	row();
	if (!tally_check(ok && count(RE_GIVEN_ANY, 0) == 3,
	    "nics: three e1000e, each given whole to the one trunk")) {
		show("uplink|trunk|launch|dhcp|given", 0, 10);
		tally_skip_note(PLAN_NICS - 1, "no trunk with three NICs");
		V.row += PLAN_NICS - 1;
		goto out;
	}
	row();
	at = wait_re(RE_UPL_LEASE, 0, 30000);
	e2e_log_line(L(), at, line, sizeof(line));
	upl_place(line, p1, sizeof(p1));
	port = place_port(p1);
	if (!tally_check(at != -1 && port != NULL,
	    "nics: the lease on one wired NIC, its place in the net VM one "
	    "of -A's on the hub"))
		show("trunk: uplink|net: uplink|net: dhcp|given", 0, 6);
	/*
	 * The carrying NIC's cable out: the other carries once the first has
	 * had none NET_AGENT_HOLD ticks, and the lease is on it.
	 */
	m = mark();
	d = e2e_ms();
	if (port == NULL || port_link(port, 0) != 0)
		printf("    QMP: the carrying NIC not taken down\n");
	for (t = d + 15000; w == 0 && e2e_ms() < t; e2e_sleep(100)) {
		stop_check();
		if (seen(RE_WIRED_MOVE, m))
			w = e2e_ms();
	}
	at = wait_re(RE_UPL_LEASE, m, 60000);
	e2e_log_line(L(), at, line, sizeof(line));
	upl_place(line, p2, sizeof(p2));
	row();
	if (tally_check(w != 0 && w - d >= 5000 && seen(RE_UPL_WIRED, m) &&
	    at != -1 && p2[0] != '\0' && strcmp(p2, p1) != 0 &&
	    strcmp(p2, "00:00.0") != 0,
	    "nics: the carrying NIC's cable out past the hold: the uplink "
	    "on the other, its lease there, another place"))
		timing("the cable out to the wired NIC's move", w - d, 0, 100);
	else {
		tally_detail("move after %lld ms; lease on %s, was %s",
		    w != 0 ? w - d : -1, p2, p1);
		show("net: wired|net: uplink|trunk: uplink|net: dhcp", m, 8);
	}
	if (port != NULL && port_link(port, 1) != 0)
		printf("    QMP: the carrying NIC not put back up\n");
	e2e_sleep(3000);
	row();
	if (!tally_check(count(RE_STARTED, 0) == 1 &&
	    count(RE_TRUNK_END, 0) == 0 && trunk_pid(NULL) == tpid,
	    "nics: the broken NIC stops nothing: one trunk, never ended"))
		show("trunk:|net: a wired|e1000e", 0, 8);
out:
	if (V.r == &V.r3)
		wm_stop(&V.r3);
	srv_stop(&V.srv);
	if (vpfd != -1)
		(void)close(vpfd);
	if (tpfd != -1)
		(void)close(tpfd);
}

/*
 * The fds of pid that are /dev/net/tun, into fds: their count, or -1.
 * A tap has no name of its own in /proc: each one reads as the node.
 */
static int
tun_fds(pid_t pid, int *fds, int max)
{
	char		 dir[64], path[320], link[64];
	struct dirent	*d;
	DIR		*dp;
	ssize_t		 n;
	int		 k = 0;

	(void)snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
	if ((dp = opendir(dir)) == NULL)
		return (-1);
	while ((d = readdir(dp)) != NULL) {
		if (d->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path), "%s/%s", dir, d->d_name);
		if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
			continue;
		link[n] = '\0';
		if (strcmp(link, "/dev/net/tun") != 0)
			continue;
		if (k == max) {
			(void)closedir(dp);
			return (-1);
		}
		fds[k++] = atoi(d->d_name);
	}
	(void)closedir(dp);
	return (k);
}

/*
 * The monitor's one tun fd and the trunk's one are the same open file,
 * the tap: kcmp, KCMP_FILE.  -1 for a kcmp that cannot answer (ENOSYS,
 * EPERM), which fails its row, never skips it.
 */
static int
same_tap(pid_t mon, pid_t trunk)
{
	int	mf[4], tf[4];

	if (tun_fds(mon, mf, 4) != 1 || tun_fds(trunk, tf, 4) != 1)
		return (0);
	switch (syscall(SYS_kcmp, mon, trunk, KCMP_FILE, mf[0], tf[0])) {
	case 0:
		return (1);
	case -1:
		printf("    kcmp: %s\n", strerror(errno));
		return (-1);
	default:
		return (0);
	}
}

/* Whether a swmc link is in the host's netns: a container's tap left. */
static int
swmc_left(void)
{
	struct if_nameindex	*ni, *p;
	int			 left = 0;

	if ((ni = if_nameindex()) == NULL)
		return (1);
	for (p = ni; p->if_index != 0; p++)
		if (strncmp(p->if_name, "swmc", 4) == 0) {
			printf("    %s is in the host's netns\n", p->if_name);
			left = 1;
		}
	if_freenameindex(ni);
	return (left);
}

/* The inode of a namespace link, or 0. */
static unsigned long
ns_ino(const char *path)
{
	struct stat	st;

	return (stat(path, &st) == 0 ? (unsigned long)st.st_ino : 0);
}

/*
 * The container's home, CT_UID's, beside the runtime dir and not under
 * it: the launcher opens it as CT_UID, every directory on the way judged
 * (64b5556), and the runtime dir stays 0700.  dirs() makes it.
 */
static int
ct_home(char *home, size_t len)
{
	(void)snprintf(home, len, "%s.ct-home", V.work);
	return (0);
}

/*
 * The container's root in the roots' store: ROOTFS bound at /srv/vmsw in a
 * mount namespace of the run's own, once, which the monitor it starts
 * inherits (root_store.h).  The launcher makes nothing in a root, so ROOTFS's
 * .old_root is made here if absent, said.  The path, or NULL.
 */
static const char *
ct_root(void)
{
	static char	path[64];
	char		p[PATH_MAX];

	if (path[0] != '\0')
		return (path);
	(void)snprintf(p, sizeof(p), "%s/.old_root", V.rootfs);
	if (mkdir(p, 0755) == 0)
		printf("    setup: made %s (a mount point the launcher no "
		    "longer makes)\n", p);
	else if (errno != EEXIST)
		return (NULL);
	if (root_store_bind(V.rootfs, "vmsw", path, sizeof(path)) != 0) {
		path[0] = '\0';
		return (NULL);
	}
	return (path);
}

/*
 * A nat container's lines: the operator's rootfs in the store (root),
 * build's scrotwmd by a read-only mount of its directory and a home it
 * owns, both in the launcher's /tmp (a nat container mounts nothing under
 * /run, and the tree carries no mount point of theirs), workspace 4, its
 * two programs.
 */
static void
conf_ct(FILE *f, const char *home, const char *root)
{
	char	d[PATH_MAX];

	(void)snprintf(d, sizeof(d), "%s/build/bin/scrotwmd", V.root);
	fprintf(f, "session_isolation[%s]\t= container\n", CT);
	fprintf(f, "session_uid[%s]\t= %u\n", CT, (unsigned)CT_UID);
	fprintf(f, "session_rootfs[%s]\t= %s\n", CT, root);
	fprintf(f, "session_daemon[%s]\t= /tmp/scrotwmd/scrotwmd\n", CT);
	fprintf(f, "session_net[%s]\t= guest\n", CT);
	fprintf(f, "session_mount[%s]\t= %s /tmp/scrotwmd ro\n", CT, d);
	fprintf(f, "session_mount[%s]\t= %s /tmp/ct-home rw\n", CT, home);
	fprintf(f, "session_env[%s]\t= HOME=/tmp/ct-home\n", CT);
	fprintf(f, "workspace_session[4]\t= %s\n", CT);
	conf_prog(f, "probec", PROBEC_BODY, "c");
	conf_prog(f, "infoc", INFOC_BODY, "i");
}

/* The tag a session's port line names, or 0. */
static unsigned
port_tag(const char *name)
{
	char		 re[256], line[512];
	const char	*p;

	last(re_f(re, sizeof(re), RE_PORT_F, name), 0, line, sizeof(line));
	return ((p = strstr(line, "net port tag ")) == NULL ? 0 :
	    (unsigned)atoi(p + 13));
}

/*
 * Run 4, stage 5's container on the switch: one switch VM, the control,
 * and a nat container, its tap its port -- the monitor's fd, the trunk's
 * the same open file; out through the NAT and nothing else; what it is;
 * a trunk restart; its end; the lease's time server: rows 78-86.
 */
static void
run4(void)
{
	struct wit	 w;
	const char	*root = NULL;
	char		 ups[IFNAMSIZ], home[PATH_MAX];
	char		 re[256], line[1024], tag[16], want[64];
	char		*dns[] = { V.dnsd, (char *)"10.9.0.54",
		    (char *)"198.51.100.1", (char *)"3600", NULL };
	/* The lease's time server (option 42), 97 s ahead: no net_ntp here. */
	char		*ntps[] = { V.ntpd, (char *)"10.9.0.123", (char *)"97",
		    (char *)"3600", NULL };
	long long	 step;
	FILE		*f;
	size_t		 m, md;
	pid_t		 tpid = 0, tnew = 0;
	int		 vpfd = -1, cpfd = -1, tpfd = -1, tnfd = -1, i, ok;
	int		 fds[4];

	lname(ups, 'k');
	srv_stop(&V.srv);
	srv_stop(&V.dns);
	srv_stop(&V.ntpp);
	uplink_ns_close(V.uns);
	(void)strlcpy(V.ups, ups, sizeof(V.ups));
	ok = (V.uns = e2e_ns_new()) != -1 && uplink_wire(ups, 1) == 0 &&
	    dhcp_start("ok", ups) == 0 &&
	    srv_spawn(&V.dns, "dns-s5.log", dns) == 0 &&
	    srv_spawn(&V.ntpp, "ntp-s5.log", ntps) == 0 &&
	    ct_home(home, sizeof(home)) == 0 && (root = ct_root()) != NULL &&
	    (f = conf_open("swm-s5.conf")) != NULL;
	if (ok) {
		conf_head(f);
		conf_session(f, SW, "guest", SW_UID);
		conf_ct(f, home, root);
		fprintf(f, "workspace_session[1]\t= %s\n", SW);
		fprintf(f, "session_default\t\t= %s\n", SW);
		conf_prog(f, "probe4", PROBE4_BODY, "p");
		fprintf(f, "net_uplink\t\t= auto\n");
		fprintf(f, "net_dns\t\t\t= 10.9.0.54\n");
		(void)fclose(f);
		(void)wait_released(SW);
		(void)wait_released(CT);
		ok = wm_start(&V.r4, "wm-s5.log") == 0 &&
		    wm_display(&V.r4) == 0 && wait_launch(SW) == 0 &&
		    wait_launch(CT) == 0 &&
		    launched(SW, SW_UID, &vpfd) > 0 &&
		    launched_as(CT, "swm-wl", CT_UID, &cpfd) > 0 &&
		    wait_re(RE_STARTED, 0, 30000) != -1 &&
		    (tpid = trunk_pid(&tpfd)) > 0 &&
		    wait_re(RE_READY, 0, 90000) != -1 &&
		    wait_re(RE_LEASE, 0, 90000) != -1;
	}
	if (!ok) {
		if (V.r == &V.r4)
			show("session|trunk|launch|dhcp", 0, 8);
		tally_fail("stage 5's container run did not come up: a VM, "
		    "the container, a trunk ready, a lease");
		tally_skip_note(PLAN_RUN4 - 1, "no container run");
		V.row += PLAN_RUN4;
		goto out;
	}
	(void)snprintf(tag, sizeof(tag), "%u", port_tag(CT));

	row();
	if (!tally_check(seen(re_f(re, sizeof(re), RE_CT_SWITCH_F, CT), 0) &&
	    strcmp(tag, "2") == 0, "5: a nat container takes the switch, as "
	    "tag 2"))
		show("session " CT, 0, 6);
	/* Its ADD sent once the tap is in its netns: eth0.2 up. */
	(void)wait_re(re_f(re, sizeof(re), RE_UP_F, tag), 0, 60000);
	row();
	if (!tally_check(same_tap(V.r->mon, tpid) == 1,
	    "5: the monitor's tap and the trunk's one tun fd: one open file"))
		tally_detail("tun fds: monitor %d, trunk %d",
		    tun_fds(V.r->mon, fds, 4), tun_fds(tpid, fds, 4));
	row();
	ok = probe_in_client("4", "c", RE_PROBEC, "", line, sizeof(line),
	    &w) == 0 && e2e_match(RE_F_CT, line) && w.nat >= 1 && w.lan == 0;
	if (!tally_check(ok, "5: the container reaches the host past the "
	    "uplink (NAT); not its gateway, the VM or the LAN"))
		tally_detail("%s; SYNs on the wire: nat %d lan %d", line,
		    w.nat, w.lan);
	row();
	ok = run_in_client("1", "p", RE_PROBE4_F, SW, line, sizeof(line)) ==
	    0 && e2e_match(RE_F_P4, line);
	if (!tally_check(ok, "5: the VM does not reach the container"))
		tally_detail("%s", line);
	/*
	 * Its resolver its gateway, bound read-only, and a name resolved
	 * through it: the net VM asked net_dns, from the lease.
	 */
	row();
	md = e2e_log_end(&V.dns.log);
	ok = run_in_client("4", "i", RE_PROBEI, "", line, sizeof(line)) == 0;
	ok = ok && strstr(line, " ro=1 rs=nameserver_100.64.0.9 "
	    "dns=198.51.100.1") != NULL &&
	    e2e_log_wait(&V.dns.log, RE_DNS_SEEN, md, 5000) != -1;
	if (!tally_check(ok, "5: its resolver its gateway, read-only; a "
	    "name resolved through the net VM"))
		tally_detail("%s", line);
	/* What it runs as: its uid, no caps, a netns not this test's. */
	row();
	(void)snprintf(want, sizeof(want), "ns=net:[%lu] ",
	    ns_ino("/proc/self/ns/net"));
	ok = strstr(line, " id=500004 cap=0000000000000000 ns=net:[") !=
	    NULL && strstr(line, want) == NULL;
	if (!tally_check(ok, "5: the container: its uid, no caps, its own "
	    "netns"))
		tally_detail("%s; this test's %s", line, want);
	/* The trunk killed: the new one takes the tap again. */
	row();
	m = mark();
	(void)e2e_signal(tpfd, SIGKILL);
	ok = wait_re(RE_STARTED, m, 30000) != -1 &&
	    (tnew = trunk_pid(&tnfd)) > 0 && tnew != tpid &&
	    wait_re(re_f(re, sizeof(re), RE_UP_F, tag), m, 90000) != -1 &&
	    wait_re(RE_LEASE, m, 90000) != -1 && same_tap(V.r->mon, tnew) == 1;
	ok = ok && probe_in_client("4", "c", RE_PROBEC, "", line,
	    sizeof(line), &w) == 0 && e2e_match(RE_F_CT, line) && w.nat >= 1;
	if (!tally_check(ok, "5: a new trunk takes the tap again; the "
	    "container out again"))
		tally_detail("trunk %d; %s", (int)tnew, line);
	/*
	 * Its end: the slot held, the net VM's DROPPED, eth0.2 down and its
	 * conntrack flushed; no tun fd held, the device gone with the netns.
	 */
	row();
	m = mark();
	(void)e2e_signal(cpfd, SIGKILL);
	ok = wait_re(re_f(re, sizeof(re), RE_HELD_F, tag), m, 30000) != -1 &&
	    wait_re(re_f(re, sizeof(re), RE_DROPPED_F, tag), m, 30000) !=
	    -1 && seen(re_f(re, sizeof(re), RE_DOWN_F, tag), m) &&
	    seen(re_f(re, sizeof(re), RE_FLUSH_F, tag), m);
	for (i = 0; i < 100 && (tun_fds(V.r->mon, fds, 4) != 0 ||
	    tun_fds(tnew, fds, 4) != 0); i++)
		e2e_sleep(100);
	if (!tally_check(ok && tun_fds(V.r->mon, fds, 4) == 0 &&
	    tun_fds(tnew, fds, 4) == 0 && !swmc_left(), "5: the container "
	    "gone: held, DROPPED, down, flushed; no tun fd, no swmc link"))
		show("trunk: tag|eth0\\.|tag [0-9]+: its", m, 8);
	/*
	 * The time with no net_ntp, as an install lays it down: the
	 * net VM's ntpd asks the lease's server (option 42), and its 97 s
	 * step reaches dom0 as one STEP, taken.  The trunk restarted above
	 * is a new boot of the net VM, which steps again; a test's init applied
	 * none, so dom0 is still 97 s off, and the closed window refuses it.
	 */
	row();
	step = 0;
	if (wait_re(RE_STEP_DEV, 0, 90000) != -1) {
		e2e_log_line(L(), e2e_log_find(L(), RE_STEP_DEV, 0), line,
		    sizeof(line));
		(void)field_after(line, "time: step of ", &step);
	}
	if (!tally_check(seen(RE_NTP_LEASE, 0) &&
	    e2e_log_find(&V.ntpp.log, RE_NTP_ASKED, 0) != -1 &&
	    step > 96500000000LL && step < 97500000000LL &&
	    count(RE_STEP_TAKEN, 0) == 1,
	    "5: no net_ntp: the net VM's ntpd asks the lease's server; its "
	    "97 s step reaches dom0 as one STEP, taken")) {
		show("net: ntp|time: ", 0, 8);
		e2e_log_show(&V.ntpp.log, ".", 0, 2);
	}
out:
	if (V.r == &V.r4)
		wm_stop(&V.r4);
	srv_stop(&V.srv);
	srv_stop(&V.dns);
	if (vpfd != -1)
		(void)close(vpfd);
	if (cpfd != -1)
		(void)close(cpfd);
	if (tpfd != -1)
		(void)close(tpfd);
	if (tnfd != -1)
		(void)close(tnfd);
}

/*
 * Run 5: no net_uplink, a nat container alone.  No net VM routes it, so
 * it has no network, said -- never the dom0's tap: rows 87-89.
 */
static void
run5(void)
{
	char	home[PATH_MAX], re[256], line[1024];
	FILE	*f;
	const char	*root = NULL;
	int	ok;

	ok = ct_home(home, sizeof(home)) == 0 && (root = ct_root()) != NULL &&
	    (f = conf_open("swm-s5none.conf")) != NULL;
	if (ok) {
		conf_head(f);
		conf_ct(f, home, root);
		fprintf(f, "session_default\t\t= %s\n", CT);
		(void)fclose(f);
		(void)wait_released(CT);
		ok = wm_start(&V.r5, "wm-s5none.log") == 0 &&
		    wm_display(&V.r5) == 0 && wait_launch(CT) == 0;
	}
	if (!ok) {
		if (V.r == &V.r5)
			show("session|launch", 0, 8);
		tally_fail("the container-alone run did not come up");
		tally_skip_note(PLAN_RUN5 - 1, "no container-alone run");
		V.row += PLAN_RUN5;
		goto out;
	}
	row();
	if (!tally_check(seen(re_f(re, sizeof(re), RE_CT_NONE_F, CT), 0),
	    "5: no net VM routes a nat container: said, no network"))
		show("session " CT, 0, 6);
	row();
	if (!tally_check(!seen(re_f(re, sizeof(re), RE_PORT_F, CT), 0) &&
	    !seen(RE_STARTED, 0) && !swmc_left(),
	    "5: no port, no trunk, no tap -- and not the dom0's"))
		show("session " CT "|trunk|tap", 0, 6);
	row();
	ok = run_in_client("4", "c", RE_PROBEC, "", line, sizeof(line)) == 0 &&
	    e2e_match(RE_F_CTNONE, line);
	if (!tally_check(ok, "5: its probe fails at once: no route"))
		tally_detail("%s", line);
out:
	if (V.r == &V.r5)
		wm_stop(&V.r5);
}

/* The load, the nice and the rev, said at the start and the end. */
static void
context(const char *when)
{
	char	buf[256], path[PATH_MAX], rev[128] = "?";
	FILE	*f;
	int	fd;
	ssize_t	n;

	buf[0] = '\0';
	if ((fd = open("/proc/loadavg", O_RDONLY | O_CLOEXEC)) != -1) {
		n = read(fd, buf, sizeof(buf) - 1);
		buf[n > 0 ? n : 0] = '\0';
		buf[strcspn(buf, "\n")] = '\0';
		(void)close(fd);
	}
	(void)snprintf(path, sizeof(path), "%s/.git/HEAD", V.root);
	if ((f = fopen(path, "re")) != NULL) {
		if (fgets(rev, sizeof(rev), f) != NULL)
			rev[strcspn(rev, "\n")] = '\0';
		(void)fclose(f);
	}
	if (strncmp(rev, "ref: ", 5) == 0) {
		(void)snprintf(path, sizeof(path), "%s/.git/%s", V.root,
		    rev + 5);
		if ((f = fopen(path, "re")) != NULL) {
			if (fgets(rev, sizeof(rev), f) != NULL)
				rev[strcspn(rev, "\n")] = '\0';
			(void)fclose(f);
		}
	}
	printf("    %s: load %s; nice %d; rev %s\n", when, buf, nice(0), rev);
}

/*
 * No process of the run's uids before it starts: one left by another
 * run would be swept, and blamed, as this one's.
 */
static void
uid_guard(void)
{
	static const unsigned	uids[] = { TRUNK_UID, SW_UID, NO_UID, SW2_UID,
		CT_UID, SRV_UID };
	pid_t			p[8];
	size_t			i;
	int			n;

	for (i = 0; i < sizeof(uids) / sizeof(uids[0]); i++)
		if ((n = e2e_uid_procs(uids[i], p, 8)) != 0)
			tally_skip("uid %u has %s (pid %d): a run not swept; "
			    "refusing", uids[i], n < 0 ? "many processes" :
			    "a process", n > 0 ? (int)p[0] : -1);
}

/* What the run needs: a skip for what is not here, as the shell's. */
static void
preflight(int *made_root)
{
	struct stat	st;
	char		p[PATH_MAX];

	if (access(V.wl_src, X_OK) != 0)
		tally_skip("no swm-wl at %s", V.wl_src);
	if (access(V.vmm_src, X_OK) != 0)
		tally_skip("no swm-vmm at %s (make vmm, or make musl-dom0)",
		    V.vmm_src);
	if (stat(V.rootfs, &st) != 0 || !S_ISDIR(st.st_mode))
		tally_skip("no rootfs at %s", V.rootfs);
	if (access("/dev/kvm", F_OK) != 0)
		tally_skip("no /dev/kvm");
	cgroup_guard(made_root);
	uid_guard();
	if (on_path("mkfs.xfs", p, sizeof(p)) != 0)
		tally_skip("no mkfs.xfs");
	(void)snprintf(p, sizeof(p), "%s/build/kernel/index", V.root);
	if (access(p, R_OK) != 0)
		tally_skip("no kernel artifacts (make kernel)");
	if (kernel_file(V.root, "guest-std", V.blob, sizeof(V.blob)) != 0)
		tally_skip("no guest-std blob");
}

/* A file copied into the staged tree at rel, root's, at mode. */
static int
stage_file(const char *src, const char *rel, mode_t mode)
{
	char	dst[PATH_MAX];

	(void)snprintf(dst, sizeof(dst), "%s/%s", V.tree, rel);
	return (copy_file(src, dst, mode));
}

/*
 * The tree the appliance ships (make pkg), root's, on /scratch:
 * the swm-wl and swm-vmm under test in bin, the marker the launcher's
 * walk looks for (session_launcher_tree_root), the tree key, and
 * build's signed index and kernels.  The monitor takes the trunk's VMM
 * from it (monitor_trunk_find), the launcher verifies the kernels in it,
 * and the clients run its swm-vmm; the configs are in its etc
 * (conf_open).  Swept with the run.
 */
static int
stage(void)
{
	static const char	*subs[] = { "bin", "etc", "kernel",
		"kernel/keys", "build", "build/kernel" };
	static const char	*data[] = { "kernel/TREE",
		"kernel/keys/kernel.pub", "build/kernel/index",
		"build/kernel/index.sig" };
	static const char	*blobs[] = { "guest-std", "netvm" };
	char			 p[PATH_MAX];
	size_t			 i, rl;

	/*
	 * On L1's scratch disk (vmsw_l1.sh), root's to /: the launcher trusts
	 * no tree under a directory another uid owns, and the dom0, PID 1,
	 * mounts a tmpfs of its own on /tmp, which would hide it.
	 */
	(void)strlcpy(V.tree, "/scratch/tree.XXXXXX", sizeof(V.tree));
	if (mkdtemp(V.tree) == NULL)
		return (-1);
	e2e_state("dir %s", V.tree);
	if (chmod(V.tree, 0755) != 0)
		return (-1);
	for (i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", V.tree, subs[i]);
		if (mkdir(p, 0755) != 0 || chmod(p, 0755) != 0)
			return (-1);
	}
	if (stage_file(V.wl_src, "bin/swm-wl", 0755) != 0 ||
	    stage_file(V.vmm_src, "bin/swm-vmm", 0755) != 0)
		return (-1);
	for (i = 0; i < sizeof(data) / sizeof(data[0]); i++) {
		(void)snprintf(p, sizeof(p), "%s/%s", V.root, data[i]);
		if (stage_file(p, data[i], 0644) != 0)
			return (-1);
	}
	/* A blob the index does not name is left out: run() says so. */
	rl = strlen(V.root) + 1;
	for (i = 0; i < sizeof(blobs) / sizeof(blobs[0]); i++)
		if (kernel_file(V.root, blobs[i], p, sizeof(p)) == 0 &&
		    stage_file(p, p + rl, 0644) != 0)
			return (-1);
	(void)snprintf(V.swm_wl, sizeof(V.swm_wl), "%s/bin/swm-wl", V.tree);
	(void)snprintf(V.vmm, sizeof(V.vmm), "%s/bin/swm-vmm", V.tree);
	if (kernel_file(V.tree, "guest-std", V.blob, sizeof(V.blob)) != 0) {
		errno = ENOENT;
		return (-1);
	}
	return (0);
}

/* The run's directories and what the sweep must undo, said first. */
static int
dirs(int made_root)
{
	static const char	*cgs[] = { SW, SW2, NO, CT, "net.trunk" };
	static const unsigned	 uids[] = { TRUNK_UID, SW_UID, NO_UID,
		SW2_UID, CT_UID, SRV_UID };
	struct statvfs		 sv;
	char			 p[PATH_MAX];
	size_t			 i;

	context("start");
	/*
	 * Each made before it is named, so a name taken already ends the run
	 * and is never swept as the run's.  A crash between the two leaves an
	 * empty directory at worst.  On L1's scratch disk, never /tmp: the
	 * dom0 mounts a /tmp of its own, and a container's home in this one
	 * is no source its launcher sees.
	 */
	(void)snprintf(V.work, sizeof(V.work), "/scratch/work.%d",
	    (int)getpid());
	if (mkdir(V.work, 0700) != 0)
		return (-1);
	e2e_state("mounts %s", V.work);
	e2e_state("dir %s", V.work);
	if (chown(V.work, V.op.uid, V.op.gid) != 0)
		return (-1);
	(void)ct_home(p, sizeof(p));
	if (mkdir(p, 0700) != 0)
		return (-1);
	e2e_state("dir %s", p);
	if (chown(p, CT_UID, CT_UID) != 0)
		return (-1);
	/* The volumes on L1's scratch disk, XFS: 9p has no fallocate. */
	(void)snprintf(V.voldir, sizeof(V.voldir), "/scratch/vol.%d",
	    (int)getpid());
	if (mkdir(V.voldir, 0700) != 0)
		return (-1);
	e2e_state("loops %s", V.voldir);
	e2e_state("dir %s", V.voldir);
	if (made_root)
		e2e_state("cgroup %s", CG_ROOT);
	for (i = 0; i < sizeof(cgs) / sizeof(cgs[0]); i++) {
		(void)snprintf(p, sizeof(p), CG_ROOT "/%s", cgs[i]);
		e2e_state("cgroup %s", p);
	}
	for (i = 0; i < sizeof(uids) / sizeof(uids[0]); i++)
		e2e_state("uid %u", uids[i]);
	/*
	 * Three 4 G volumes (the rootfs check-vm makes, 2.1 G) on a box
	 * others share: room for them first.
	 */
	if (statvfs(V.voldir, &sv) != 0 ||
	    (unsigned long long)sv.f_bavail * sv.f_frsize < 13ULL << 30) {
		printf("    free: %llu bytes under %s, 13 G wanted\n",
		    (unsigned long long)sv.f_bavail * sv.f_frsize, V.voldir);
		errno = ENOSPC;
		return (-1);
	}
	return (0);
}

/* The first run's servers, in the servers' netns, dropped. */
static int
servers(void)
{
	char	*bulk[] = { V.bulkd, (char *)"198.51.100.1", (char *)"7000",
		    (char *)"8388608", (char *)"3600", NULL };
	char	*dns[] = { V.dnsd, (char *)"10.9.0.54",
		    (char *)"198.51.100.1", (char *)"3600", NULL };
	char	*ntps[] = { V.ntpd, (char *)"10.9.0.123", (char *)"3600",
		    (char *)"7200", NULL };
	char	*ntpc[] = { V.ntpd, (char *)"10.9.0.124", (char *)"181",
		    (char *)"7200", NULL };

	return (dhcp_start("ok", V.ups) == 0 &&
	    srv_spawn(&V.bulk, "bulk.log", bulk) == 0 &&
	    srv_spawn(&V.dns, "dns.log", dns) == 0 &&
	    srv_spawn(&V.ntpp, "ntp.log", ntps) == 0 &&
	    srv_spawn(&V.ntpcp, "ntpc.log", ntpc) == 0 ? 0 : -1);
}

/* Runs 1 to 5, the full suite's, each past a clean gate. */
static void
runs(void)
{
	run1();
	stop_check();
	if (gate() != 0) {
		tally_fail("the first run left processes or cgroups: the "
		    "second boot cannot be read");
		(void)left_now(1);
		tally_skip_note(PLAN_RUN2 - 1 + 1, "no second boot; nor 4a's "
		    "second");
		V.row += PLAN_RUN2;
		rows4a(0);
		V.row++;		/* 4a's second, skipped */
	} else
		rows4a(run2());
	if (gate() != 0) {
		tally_fail("a run left processes or cgroups: stage 4's run "
		    "cannot be read");
		(void)left_now(1);
		tally_skip_note(PLAN_S4 - 1, "no stage 4 run");
		V.row += PLAN_S4;
	} else
		run3();
	if (gate() != 0) {
		tally_fail("a run left processes or cgroups: stage 5's "
		    "container runs cannot be read");
		(void)left_now(1);
		tally_skip_note(PLAN_RUN4 + PLAN_RUN5 - 1, "no container run");
		V.row += PLAN_RUN4 + PLAN_RUN5;
	} else {
		run4();
		if (gate() != 0) {
			tally_fail("the container run left processes or "
			    "cgroups: the container-alone run cannot be read");
			(void)left_now(1);
			tally_skip_note(PLAN_RUN5 - 1, "no container-alone run");
			V.row += PLAN_RUN5;
		} else
			run5();
	}
}

static int
run(void *arg)
{
	FILE		*f;
	const char	*why;
	char		 bad[4096], p[PATH_MAX];
	int		 made_root, i, plan;

	plan = nics_mode() ? PLAN_NICS : PLAN;
	tally_plan(plan);
	V.base = e2e_ns_base();
	V.srvns = -1;
	V.uns = -1;
	preflight(&made_root);
	if (dirs(made_root) != 0) {
		tally_fail("the run's directories: %s", strerror(errno));
		tally_skip_note(plan - 1, "no run");
		return (tally_done());
	}
	if (stage() != 0) {
		tally_fail("the staged tree %s: %s", V.tree, strerror(errno));
		tally_skip_note(plan - 1, "no tree");
		return (tally_done());
	}
	if (kernel_file(V.tree, "netvm", V.netvm, sizeof(V.netvm)) != 0) {
		tally_fail("no netvm blob: the trunk has no kernel (make "
		    "kernel)");
		tally_skip_note(plan - 1, "no trunk to read");
		return (tally_done());
	}
	bad[0] = '\0';
	(void)snprintf(p, sizeof(p), "%s/kernel/TREE", V.tree);
	(void)tree_ok(p, 0, bad, sizeof(bad));
	(void)tree_ok(V.vmm, 1, bad, sizeof(bad));
	if (bad[0] != '\0') {
		tally_fail("group- or other-writable, or another's, so the "
		    "monitor starts no trunk:%s (chmod go-w)", bad);
		tally_skip_note(plan - 1, "no trunk to read");
		return (tally_done());
	}
	if (on_path("wtype", V.wtype, sizeof(V.wtype)) != 0) {
		tally_fail("no wtype: the probe cannot be run in a guest");
		tally_skip_note(plan - 1, "no probe");
		return (tally_done());
	}
	lname(V.ups, 'b');
	why = access(V.dhcpd, X_OK) != 0 || access(V.bulkd, X_OK) != 0 ||
	    access(V.dnsd, X_OK) != 0 || access(V.ntpd, X_OK) != 0 ?
	    "no dhcp_serve, bulk_serve, dns_serve or ntp_serve (make "
	    "check-vm builds them)" : (V.uns = e2e_ns_new()) == -1 ?
	    "no servers' netns" : uplink_wire(V.ups, 1) != 0 ?
	    "the servers' NIC not moved or set (test_vm_switch_boot.sh's L1 "
	    "alone has it)" : servers() != 0 ? "a server did not start" : NULL;
	if (why != NULL) {
		tally_fail("the uplink's wire: %s: %s", why, strerror(errno));
		tally_skip_note(plan - 1, "no uplink");
		return (tally_done());
	}
	if (volumes() != 0) {
		tally_skip_note(plan, "the volumes were not made");
		return (tally_done());
	}
	if ((f = conf_open("swm.conf")) == NULL) {
		tally_fail("the config: %s", strerror(errno));
		tally_skip_note(plan - 1, "no config");
		return (tally_done());
	}
	conf_head(f);
	conf_session(f, NO, "none", NO_UID);
	conf_session(f, SW, "guest", SW_UID);
	/* SW2 is guest too: with a net VM and an uplink it takes the switch (5). */
	conf_session(f, SW2, "guest", SW2_UID);
	fprintf(f, "workspace_session[1]\t= %s\n", SW);
	fprintf(f, "workspace_session[2]\t= %s\n", NO);
	fprintf(f, "workspace_session[3]\t= %s\n", SW2);
	fprintf(f, "session_default\t\t= %s\n", SW);
	conf_prog(f, "probe", PROBE_BODY, "p");
	conf_prog(f, "probe2", PROBE2_BODY, "q");
	conf_prog(f, "rtt", RTT_BODY, "r");
	conf_prog(f, "bulk", BULK_BODY, "u");
	conf_prog(f, "dnsprobe", DNS_BODY, "d");
	fprintf(f, "net_uplink\t\t= auto\n");
	fprintf(f, "net_dns\t\t\t= 10.9.0.54\n");
	fprintf(f, "net_ntp\t\t\t= 10.9.0.124\n");
	(void)fclose(f);

	if (plan == PLAN_NICS)
		run6();
	else
		runs();
	srv_stop(&V.srv);
	srv_stop(&V.bulk);
	srv_stop(&V.dns);
	srv_stop(&V.ntpp);
	srv_stop(&V.ntpcp);
	uplink_ns_close(V.uns);

	printf("\n");
	for (i = 0; i < ntimings; i++) {
		if (timings[i].limit)
			printf("timing: %s %lld ms (limit %lld ms), polled "
			    "every %d ms\n", timings[i].what, timings[i].ms,
			    timings[i].limit, timings[i].res);
		else
			printf("timing: %s %lld ms, polled every %d ms\n",
			    timings[i].what, timings[i].ms, timings[i].res);
	}
	explicit_bzero(V.master, sizeof(V.master));	/* its last use past */
	context("end");
	printf("=== the run's logs and configs in %s ===\n", V.run);
	return (tally_done());
}

int
main(int argc, char *argv[])
{
	char		 exe[PATH_MAX], out[PATH_MAX], date[32], *s;
	struct tm	 tm;
	time_t		 now = time(NULL);
	int		 i;
	struct passwd	*pw;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2 && argc != 3)
		tally_skip("usage: test_vm_switch <swm-wl> <swm-vmm> | -s");
	if (geteuid() != 0)
		tally_skip("not root (check-vm runs it under sudo)");
	/*
	 * The lock and the state file in a directory root's alone: no uid
	 * under test can write a line the sweep would act on as root.
	 */
	if (e2e_private_dir(VMSW_DIR) != 0) {
		printf("FAIL: %s: %s\n", VMSW_DIR, strerror(errno));
		return (1);
	}
	/* -s: a run's state, left by a crash, swept alone. */
	if (strcmp(argv[1], "-s") == 0)
		return (e2e_sweep(VMSW_LOCK, VMSW_STATE));
	if (argc != 3)
		tally_skip("usage: test_vm_switch <swm-wl> <swm-vmm> | -s");
	if (e2e_operator(&V.op) != 0)
		tally_skip("no SUDO_UID and SUDO_GID: run it under sudo, as "
		    "check-vm does");
	/* The dom0 compositor's user, which L1 alone has (vmsw_l1.sh). */
	if ((pw = getpwnam("_swm")) == NULL)
		tally_skip("no _swm user: run it in L1, as check-vm-switch "
		    "does");
	V.swm_uid = pw->pw_uid;
	if (getrandom(V.master, sizeof(V.master), 0) !=
	    (ssize_t)sizeof(V.master))
		tally_skip("no world master: getrandom");
	/* The tree from this program's own path: build/regress/<it>. */
	if (realpath("/proc/self/exe", exe) == NULL)
		return (1);
	for (i = 0; i < 3; i++) {
		if ((s = strrchr(exe, '/')) == NULL)
			return (1);
		*s = '\0';
	}
	if (strlen(exe) >= sizeof(V.root))
		return (1);
	(void)strlcpy(V.root, exe, sizeof(V.root));
	if (realpath(argv[1], V.wl_src) == NULL)
		(void)strlcpy(V.wl_src, argv[1], sizeof(V.wl_src));
	if (realpath(argv[2], V.vmm_src) == NULL)
		(void)strlcpy(V.vmm_src, argv[2], sizeof(V.vmm_src));
	if (getenv("ROOTFS") != NULL && getenv("ROOTFS")[0] != '\0')
		(void)strlcpy(V.rootfs, getenv("ROOTFS"), sizeof(V.rootfs));
	else
		(void)snprintf(V.rootfs, sizeof(V.rootfs), "%s/scrotwmos-root",
		    V.op.home);
	(void)snprintf(V.dhcpd, sizeof(V.dhcpd), "%s/build/regress/dhcp_serve",
	    V.root);
	(void)snprintf(V.bulkd, sizeof(V.bulkd), "%s/build/regress/bulk_serve",
	    V.root);
	(void)snprintf(V.dnsd, sizeof(V.dnsd), "%s/build/regress/dns_serve",
	    V.root);
	(void)snprintf(V.ntpd, sizeof(V.ntpd), "%s/build/regress/ntp_serve",
	    V.root);
	/*
	 * The kept directory, root's and readable, made first: what the run
	 * says goes to out.log in it, whatever way the run ends.  On L1's
	 * scratch disk, as its logs are written and read at once, which 9p
	 * does not hold to; vmsw_l1.sh copies it to build/regress after.
	 */
	(void)localtime_r(&now, &tm);
	(void)strftime(date, sizeof(date), "%Y%m%d-%H%M%S", &tm);
	(void)snprintf(V.run, sizeof(V.run), "/scratch/vmsw.%s.%d", date,
	    (int)getpid());
	if (mkdir(V.run, 0755) != 0) {
		printf("FAIL: %s: %s\n", V.run, strerror(errno));
		return (1);
	}
	printf("=== test_vm_switch: the run's logs and configs in %s ===\n",
	    V.run);
	run_path(out, sizeof(out), "out.log");
	/*
	 * A full run is some 35 minutes on an idle box; a niced one on a
	 * shared box runs longer.  An hour, then the supervisor ends it.
	 */
	return (e2e_supervise(VMSW_LOCK, VMSW_STATE,
	    "sudo test_vm_switch -s", out, run, NULL, 45000, 3600));
}
