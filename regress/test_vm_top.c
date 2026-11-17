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
 * test_vm_top -- swmtool vm top's numbers and screen, on vm_fmt.c,
 * vm_qmp.c, vm_net.c (libsession's sysfs) and libcompat's
 * humanize_number alone: fake /proc/<pid>/stat and status, two
 * query-blockstats replies (test_vm_top.blockstats: one qemu's own, its
 * device and its parent's file; the same a second on, its counters
 * moved), the CPU% and the rates worked out from them, the rows written,
 * three frames byte for byte against test_vm_top.screen (a name
 * VM_NAME_MAX long on 80 columns cut, its uptime whole), and the keys
 * made of the terminal's bytes (vt_key): a bare Esc, the arrows, sequences
 * not arrows, one cut short.  The net: tun fdinfo's "iff:" lines, and a
 * fake /proc and sysfs under /var/tmp: a qemu's taps, a multiqueue one's
 * fds counted once, one gone from sysfs not counted, their counters
 * summed as the guest sees them, the rates a second on, a tap swapped
 * (by ifindex, its name the same or not) not the same taps; a qemu with
 * no tap (user net) and one with no fds, "-".
 */

#include "installer/vm.h"
#include "lib/libcompat/humanize_number.h"
#include "tally.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A qemu's stat: comm with a ')' and a space; utime 250, stime 50. */
static const char	stat0[] = "4242 (vm-t1) x) S 1 4242 4242 0 -1 "
	"4194560 1000 0 0 0 250 50 0 0 20 0 3 0 123456 2147483648 "
	"393216 18446744073709551615 1 1 0 0 0 0 0 4096 0 0 0 0 17 2 0 0 "
	"0 0 0\n";
/* Two seconds on: utime 400, stime 100. */
static const char	stat1[] = "4242 (vm-t1) x) S 1 4242 4242 0 -1 "
	"4194560 1000 0 0 0 400 100 0 0 20 0 3 0 123456 2147483648 "
	"393216 18446744073709551615 1 1 0 0 0 0 0 4096 0 0 0 0 17 2 0 0 "
	"0 0 0\n";
static const char	status0[] = "Name:\tvm-t1\nUmask:\t0022\n"
	"State:\tS (sleeping)\nVmPeak:\t 2100000 kB\nVmSize:\t 2097152 kB\n"
	"VmHWM:\t 1600000 kB\nVmRSS:\t 1572864 kB\nRssAnon:\t 1500000 kB\n"
	"Threads:\t3\n";

/* A file's lines into b, NUL ended.  Its length, or -1. */
static long
slurp(const char *path, char *b, size_t n)
{
	FILE	*f;
	size_t	 r;

	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	r = fread(b, 1, n - 1, f);
	(void)fclose(f);
	b[r] = '\0';
	return ((long)r);
}

/*
 * The keys vt_key makes of in, a byte a ms, each "|" 150 ms (past
 * VT_ESC_MS) and no byte: each key its byte, an arrow up "<", down ">".
 */
static const char *
keys_of(const char *in)
{
	static char	 out[64];
	struct vt_esc	 e = { VT_ESC_NONE, 0 };
	int64_t		 now = 1000;
	size_t		 n = 0;
	int		 k;

	for (; *in != '\0' && n < sizeof(out) - 1; in++) {
		if (*in == '|') {
			now += 150;
			continue;
		}
		if ((k = vt_key(&e, (unsigned char)*in, now++)) == VT_KEY_UP)
			out[n++] = '<';
		else if (k == VT_KEY_DOWN)
			out[n++] = '>';
		else if (k > 0)
			out[n++] = (char)k;
	}
	out[n] = '\0';
	return (out);
}

/* The fake tree, top/proc and top/sys. */
static char	top[] = "/var/tmp/test_vm_top.XXXXXX";

/* s, a file at top/rel, its directories made. */
static void
put(const char *rel, const char *s)
{
	char	p[512], *sl;
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", top, rel);
	for (sl = p + strlen(top) + 1; (sl = strchr(sl, '/')) != NULL; sl++) {
		*sl = '\0';
		(void)mkdir(p, 0755);
		*sl = '/';
	}
	if ((f = fopen(p, "w")) != NULL) {
		(void)fputs(s, f);
		(void)fclose(f);
	}
}

/* A qemu's fd: a link to to, and its fdinfo naming iff ("": none). */
static void
fd_put(int pid, int fd, const char *to, const char *iff)
{
	char	rel[128], p[512], info[256];

	(void)snprintf(rel, sizeof(rel), "proc/%d/fdinfo/%d", pid, fd);
	(void)snprintf(info, sizeof(info), "pos:\t0\nflags:\t0104002\n"
	    "mnt_id:\t25\nino:\t1046\n%s%s%s", *iff != '\0' ? "iff:\t" : "",
	    iff, *iff != '\0' ? "\n" : "");
	put(rel, info);
	(void)snprintf(p, sizeof(p), "%s/proc/%d/fd", top, pid);
	(void)mkdir(p, 0755);
	(void)snprintf(p, sizeof(p), "%s/proc/%d/fd/%d", top, pid, fd);
	(void)symlink(to, p);
}

/* A tap's ifindex and host counters in top/sys. */
static void
tap_put(const char *tap, const char *ix, const char *rx, const char *tx)
{
	char	rel[128];

	(void)snprintf(rel, sizeof(rel), "sys/class/net/%s/ifindex", tap);
	put(rel, ix);

	(void)snprintf(rel, sizeof(rel), "sys/class/net/%s/statistics/"
	    "rx_bytes", tap);
	put(rel, rx);
	(void)snprintf(rel, sizeof(rel), "sys/class/net/%s/statistics/"
	    "tx_bytes", tap);
	put(rel, tx);
}

static int
hn(const char *want, int64_t v)
{
	char	b[8];

	(void)humanize_number(b, 5, v, "", HN_AUTOSCALE,
	    HN_DECIMAL | HN_NOSPACE | HN_B);
	return (strcmp(b, want) == 0);
}

int
main(void)
{
	static char	bs[2][8192], fix[4096], scr[4096];
	struct vt_view	v[5], lv[2];
	uint64_t	cpu0, cpu1, start, rss, rd0, wr0, rd1, wr1;
	FILE		*f;
	char		row[256], *nl;
	const char	*out;
	ssize_t		n1, n2, n3;
	long		len;
	int64_t		up;
	uint64_t	nrx0, ntx0, nrx1, ntx1;
	char		ifn[VT_IFNAME_MAX], proc[64], sys[64];
	int		taps;
	struct vt_taps	t0, t1, t2;

	tally_plan(49);

	/* /proc/<pid>/stat: utime + stime, starttime. */
	tally_check(vt_proc_stat(stat0, strlen(stat0), &cpu0, &start) == 0 &&
	    cpu0 == 300 && start == 123456 &&
	    vt_proc_stat(stat1, strlen(stat1), &cpu1, &start) == 0 &&
	    cpu1 == 500, "stat: utime + stime 300 then 500, start 123456 "
	    "(comm with ') ')");
	tally_check(vt_proc_stat("4242 (vm-t1 S 1", 15, &cpu0, &start) ==
	    -1 && vt_proc_stat(stat0, 60, &cpu0, &start) == -1 &&
	    vt_proc_stat("", 0, &cpu0, &start) == -1,
	    "stat: no ')', cut short, empty: refused");
	tally_check(vt_proc_rss(status0, strlen(status0), &rss) == 0 &&
	    rss == 1572864ULL * 1024, "status: VmRSS 1572864 kB in bytes");
	/* A container's cgroup: cpu.stat's usage_usec, io.stat summed. */
	{
		static const char cs[] = "usage_usec 1234567\nuser_usec 1\n"
		    "system_usec 2\n";
		static const char io[] = "8:0 rbytes=1000 wbytes=200 rios=3 "
		    "wios=4 dbytes=0 dios=0\n259:0 rbytes=24 wbytes=56 "
		    "rios=1 wios=1\n";
		uint64_t	u, r, w;

		tally_check(vt_cg_cpu(cs, strlen(cs), &u) == 0 &&
		    u == 1234567, "cg cpu: usage_usec %llu",
		    (unsigned long long)u);
		tally_check(vt_cg_cpu("user_usec 5\n", 12, &u) == -1 &&
		    vt_cg_cpu("usage_usec x\n", 13, &u) == -1,
		    "cg cpu: none, or not digits, refused");
		tally_check(vt_cg_io(io, strlen(io), &r, &w) == 0 &&
		    r == 1024 && w == 256, "cg io: rbytes %llu wbytes %llu",
		    (unsigned long long)r, (unsigned long long)w);
		tally_check(vt_cg_io("", 0, &r, &w) == 0 && r == 0 && w == 0,
		    "cg io: no device, none read or written");
		tally_check(vt_cg_io("8:0 rbytes=x wbytes=1\n", 22, &r,
		    &w) == -1, "cg io: a bad count refused");
		tally_check(vt_cg_cpu("user_usec 1\nusage_usec 99\n", 26,
		    &u) == 0 && u == 99, "cg cpu: usage_usec not first, %llu",
		    (unsigned long long)u);
		tally_check(vt_cg_io("8:0 rbytes=1 wbytes=2", 21, &r, &w) ==
		    -1, "cg io: a last line cut short refused");
		tally_check(vt_cg_io("8:0 rbytes=18446744073709551615\n"
		    "8:1 rbytes=1\n", 45, &r, &w) == -1 &&
		    vt_cg_io("8:0 rbytes=99999999999999999999\n", 32, &r,
		    &w) == -1, "cg io: a sum or a count past 64 bits refused");
	}
	/* vt_slurp: a file its buffer holds read; one past, EFBIG. */
	{
		char	tmp[] = "/tmp/test_vm_top.XXXXXX", sb[16];
		int	fd;

		fd = mkstemp(tmp);
		tally_check(fd >= 0 && write(fd, "fifteen bytes!\n", 15) == 15 &&
		    vt_slurp(tmp, sb, 16) == 15 && memcmp(sb, "fifteen", 7) ==
		    0, "slurp: 15 bytes in 16 read whole");
		errno = 0;
		tally_check(vt_slurp(tmp, sb, 15) == -1 && errno == EFBIG,
		    "slurp: 15 bytes in 15 refused, EFBIG (errno %d)", errno);
		if (fd >= 0) {
			(void)close(fd);
			(void)unlink(tmp);
		}
	}
	tally_check(vt_proc_rss("Name:\tx\nVmHWM:\t 1 kB\n", 22, &rss) == -1 &&
	    vt_proc_rss("VmRSS:\t 12 MB\n", 14, &rss) == -1,
	    "status: no VmRSS, or not kB: refused");

	/* CPU%: 200 ticks at 100 Hz over 2 s, 100%; 150 over 1 s, 150%. */
	tally_check(vt_cpu10(300, 1000, 500, 3000, 100) == 1000 &&
	    vt_cpu10(0, 0, 150, 1000, 100) == 1500 &&
	    vt_cpu10(0, 0, 1, 3000, 100) == 3,
	    "cpu%%: 100.0, 150.0, 0.3 in tenths");
	tally_check(vt_cpu10(500, 1000, 300, 2000, 100) == -1 &&
	    vt_cpu10(0, 1000, 10, 1000, 100) == -1 &&
	    vt_cpu10(0, 0, 10, 1000, 0) == -1,
	    "cpu%%: ticks back, no time, no hz: none");

	/* Uptime: started 1234.56 s after boot, now 3725 s later. */
	up = vt_uptime(123456, 1234560 + 3725000, 100);
	vm_uptime_str(row, sizeof(row), (time_t)up);
	tally_check(up == 3725 && strcmp(row, "1h2m") == 0,
	    "uptime: 3725 s, 1h2m (%lld)", (long long)up);

	/* query-blockstats: the device's stats, its parent's not added. */
	tally_check(slurp(TEST_DIR "/test_vm_top.blockstats", bs[0],
	    sizeof(bs[0])) > 0 && (nl = strchr(bs[0], '\n')) != NULL,
	    "blockstats: the recorded replies read");
	nl = strchr(bs[0], '\n');
	if (nl == NULL)
		return (tally_done());
	(void)strlcpy(bs[1], nl + 1, sizeof(bs[1]));
	*nl = '\0';
	if ((nl = strchr(bs[1], '\n')) != NULL)
		*nl = '\0';
	tally_check(qmp_blockstats(bs[0], strlen(bs[0]), &rd0, &wr0) == 0 &&
	    rd0 == 512 && wr0 == 0, "blockstats: qemu's reply, rd 512 wr 0");
	tally_check(qmp_blockstats(bs[1], strlen(bs[1]), &rd1, &wr1) == 0 &&
	    rd1 == 1573376 && wr1 == 348160,
	    "blockstats: a second on, its parent's 999999 not counted");
	tally_check(qmp_blockstats("{\"return\": []}", 14, &rd0, &wr0) == 0 &&
	    rd0 == 0 && wr0 == 0, "blockstats: no devices, 0");
	tally_check(qmp_blockstats("{\"return\": {}}", 14, &rd0, &wr0) ==
	    -1 && qmp_blockstats("{\"error\": {\"desc\": \"x\"}}", 24, &rd0,
	    &wr0) == -1 && qmp_blockstats("{\"return\": [{\"stats\": "
	    "{\"rd_bytes\": -1}}]}", 37, &rd0, &wr0) == -1 &&
	    qmp_blockstats("{\"return\": [{\"stats\": {\"rd_bytes\": 1.5}}]}",
	    38, &rd0, &wr0) == -1 && qmp_blockstats("{\"return\": [", 12,
	    &rd0, &wr0) == -1, "blockstats: not a list, an error, a "
	    "negative, a fraction, cut short: refused");

	/* The rates: bytes a second, from the two replies 1000 ms apart. */
	tally_check(vt_rate(512, 5000, rd1, 6000) == 1572864 &&
	    vt_rate(0, 5000, wr1, 6000) == 348160 &&
	    vt_rate(0, 5000, 3000, 7000) == 1500,
	    "rates: 1572864 and 348160 a second over 1 s, 1500 over 2 s");
	tally_check(vt_rate(rd1, 5000, 512, 6000) == -1 &&
	    vt_rate(0, 6000, 1, 6000) == -1, "rates: counter back (qemu "
	    "again), no time: none");

	/* humanize_number(3): autoscale, a decimal, no space, B. */
	tally_check(hn("1.5G", 1572864LL * 1024) && hn("340K", 348160) &&
	    hn("1.5M", 1572864) && hn("0B", 0) && hn("900B", 900) &&
	    hn("1.0M", 1023 * 1024) && hn("999K", 999 * 1024),
	    "humanize: 1.5G 340K 1.5M 0B 900B 1.0M 999K");

	/* The net: tun fdinfo's "iff:" line, its interface's name. */
	tally_check(vt_fdinfo_iff("pos:\t0\nflags:\t0104002\nmnt_id:\t25\n"
	    "ino:\t1046\niff:\ttap0\n", 53, ifn, sizeof(ifn)) == 0 &&
	    strcmp(ifn, "tap0") == 0 && vt_fdinfo_iff("iff:\ttap12", 10, ifn,
	    sizeof(ifn)) == 0 && strcmp(ifn, "tap12") == 0,
	    "fdinfo: iff tap0, tap12 with no newline");
	tally_check(vt_fdinfo_iff("pos:\t0\nflags:\t02\n", 17, ifn,
	    sizeof(ifn)) == -1 && vt_fdinfo_iff("iff:\t\n", 6, ifn,
	    sizeof(ifn)) == -1 && vt_fdinfo_iff("iff:\t../x\n", 10, ifn,
	    sizeof(ifn)) == -1 && vt_fdinfo_iff("iff:\t..\n", 8, ifn,
	    sizeof(ifn)) == -1 && vt_fdinfo_iff("iff:\ta b\n", 9, ifn,
	    sizeof(ifn)) == -1 && vt_fdinfo_iff("iff:\t0123456789abcdef\n",
	    22, ifn, sizeof(ifn)) == -1, "fdinfo: no iff, empty, a '/', "
	    "'..', a space, past IFNAMSIZ: refused");

	/*
	 * A qemu's fds (4242): /dev/null, tap0 twice (multiqueue), tap1,
	 * tap9 gone from sysfs, a tun not attached, a socket.  One with no
	 * tap (4343, user net), one with no fds (4444).
	 */
	if (mkdtemp(top) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	fd_put(4242, 0, "/dev/null", "");
	fd_put(4242, 5, "/dev/net/tun", "tap0");
	fd_put(4242, 6, "/dev/net/tun", "tap0");
	fd_put(4242, 7, "/dev/net/tun", "tap1");
	fd_put(4242, 8, "/dev/net/tun", "tap9");
	fd_put(4242, 10, "/dev/net/tun", "");
	fd_put(4242, 11, "socket:[4711]", "");
	fd_put(4343, 0, "/dev/null", "");
	fd_put(4343, 3, "/dev/kvm", "");
	tap_put("tap0", "7\n", "1000\n", "5000\n");
	tap_put("tap1", "9\n", "24\n", "120\n");
	(void)snprintf(proc, sizeof(proc), "%s/proc", top);
	(void)snprintf(sys, sizeof(sys), "%s/sys", top);
	taps = vt_net(proc, sys, 4242, &t0, &nrx0, &ntx0);
	tally_check(taps == 2 && nrx0 == 5120 && ntx0 == 1024,
	    "taps: tap0 once, tap1, tap9 not; the guest's rx their tx 5120, "
	    "its tx their rx 1024 (%d, %llu, %llu)", taps,
	    (unsigned long long)nrx0, (unsigned long long)ntx0);
	tally_check(vt_net(proc, sys, 4343, &t1, &nrx1, &ntx1) == 0 &&
	    nrx1 == 0 && ntx1 == 0 && !vt_taps_same(&t1, &t1) &&
	    vt_net(proc, sys, 4444, &t1, &nrx1, &ntx1) == -1,
	    "taps: user net none, no fds -1: '-'");
	/* A second on: 1.5M in, 340K out. */
	tap_put("tap0", "7\n", "349160\n", "1577864\n");
	taps = vt_net(proc, sys, 4242, &t1, &nrx1, &ntx1);
	tally_check(taps == 2 && vt_rate(nrx0, 5000, nrx1, 6000) == 1572864 &&
	    vt_rate(ntx0, 5000, ntx1, 6000) == 348160,
	    "taps: a second on, rx 1572864 tx 348160 a second");
	tally_check(vt_taps_same(&t0, &t1) && t1.n == 2 && t1.ifx[0] == 7 &&
	    t1.ifx[1] == 9, "taps: the same a second on, ifindex 7 and 9");
	/* tap1 swapped in the same qemu: for tap2, then for a new tap1. */
	fd_put(4242, 7, "/dev/net/tun", "tap2");
	tap_put("tap2", "12\n", "0\n", "0\n");
	taps = vt_net(proc, sys, 4242, &t2, &nrx1, &ntx1);
	tally_check(taps == 2 && !vt_taps_same(&t1, &t2),
	    "taps: tap1 swapped for tap2, two still: not the same, no rate");
	fd_put(4242, 7, "/dev/net/tun", "tap1");
	tap_put("tap1", "13\n", "24\n", "120\n");
	taps = vt_net(proc, sys, 4242, &t2, &nrx1, &ntx1);
	tally_check(taps == 2 && !vt_taps_same(&t1, &t2) && t2.ifx[1] == 13,
	    "taps: tap1 made again, its name the same, its ifindex 13: not "
	    "the same, no rate");
	(void)snprintf(row, sizeof(row), "rm -rf %s", top);
	(void)system(row);

	/* The rows. */
	v[0] = (struct vt_view){ "t1", VM_UP, 1000, 1572864LL * 1024,
	    1572864, 348160, 1572864, 348160, 3725 };
	v[1] = (struct vt_view){ "forge", VM_TEMP, 3, 348160, 0, 900, -1, -1,
	    45 };
	v[2] = (struct vt_view){ "dirty-1", VM_DOWN, -1, -1, -1, -1, -1, -1,
	    -1 };
	v[3] = (struct vt_view){ "web", VM_UP, 15000, 2048, -1, -1, 900, 0,
	    200000 };
	v[4] = (struct vt_view){ "zz", VM_DOWN, -1, -1, -1, -1, -1, -1, -1 };
	vt_header(row, sizeof(row), 7, "rss");
	tally_check(strcmp(row, "name    state  cpu%  rss  read/s write/s "
	    "rx/s tx/s uptime") == 0, "header: [%s]", row);
	vt_header(row, sizeof(row), 7, "mem");
	tally_check(strcmp(row, "name    state  cpu%  mem  read/s write/s "
	    "rx/s tx/s uptime") == 0, "header, ct top's: [%s]", row);
	vt_row(row, sizeof(row), &v[0], 7);
	tally_check(strcmp(row, "t1      up    100.0 1.5G    1.5M    340K "
	    "1.5M 340K 1h2m") == 0, "row up: [%s]", row);
	vt_row(row, sizeof(row), &v[1], 7);
	tally_check(strcmp(row, "forge   temp    0.3 340K      0B    900B "
	    "   -    - 45s") == 0, "row temp, no tap: '-' [%s]", row);
	vt_row(row, sizeof(row), &v[2], 7);
	tally_check(strcmp(row, "dirty-1 down      -    -       -       - "
	    "   -    - -") == 0, "row down, its QMP silent: '-' [%s]", row);
	vt_row(row, sizeof(row), &v[3], 7);
	tally_check(strcmp(row, "web     up     1500 2.0K       -       - "
	    "900B   0B 2d7h") == 0, "row past 1000%%, its disk '-': [%s]", row);

	/* A name VM_NAME_MAX long: on 80 columns cut, "~" its last. */
	lv[0] = (struct vt_view){ "build-runner-0123456789abcdefghi", VM_UP,
	    1000, 1572864LL * 1024, 1572864, 348160, 1572864, 348160,
	    9999LL * 86400 + 23 * 3600 };
	lv[1] = (struct vt_view){ "t1", VM_DOWN, -1, -1, -1, -1, -1, -1, -1 };
	vt_row(row, sizeof(row), &lv[0], 28);
	tally_check(strcmp(row, "build-runner-0123456789abcd~ up    100.0 1.5G "
	    "   1.5M    340K 1.5M 340K 9999d23h") == 0 && strlen(row) == 80,
	    "row: a 32 long name cut to 28, uptime whole in 80: [%s]", row);
	n3 = vt_screen(scr, sizeof(scr), lv, 2, 0, 0, 80, 4, "rss", "");
	tally_check(n3 > 0 && strstr(scr, row) != NULL,
	    "screen: 80 columns, the 32 long name cut, uptime whole");
	vt_row(row, sizeof(row), &lv[0], 32);
	n3 = vt_screen(scr, sizeof(scr), lv, 2, 0, 0, 100, 4, "rss", "");
	tally_check(n3 > 0 && strstr(scr, row) != NULL && strstr(row,
	    "build-runner-0123456789abcdefghi up ") == row,
	    "screen: 100 columns, the 32 long name whole");

	/* Keys: a bare Esc eats nothing; arrows; a sequence not one, whole. */
	tally_check(strcmp(keys_of("\033q"), "q") == 0 &&
	    strcmp(keys_of("\033|q"), "q") == 0 &&
	    strcmp(keys_of("u\033d"), "ud") == 0 &&
	    strcmp(keys_of("\033\033[A"), "<") == 0,
	    "keys: a bare Esc, then q or d: the key kept; Esc Esc, an arrow");
	tally_check(strcmp(keys_of("\033[A\033[B\033OA\033OB"), "<><>") ==
	    0, "keys: the arrows, CSI and SS3");
	tally_check(strcmp(keys_of("\033[5~q"), "q") == 0 &&
	    strcmp(keys_of("\033[1;5Bq"), ">q") == 0 &&
	    strcmp(keys_of("\033Ox"), "") == 0,
	    "keys: a sequence not an arrow dropped whole, the key after kept");
	tally_check(strcmp(keys_of("\033[|q"), "q") == 0 &&
	    strcmp(keys_of("\033|[A"), "[A") == 0,
	    "keys: a sequence cut short past VT_ESC_MS dropped, the key kept");

	/* Scrolling: the selected row in view, no room left empty. */
	tally_check(vt_scroll(9, 0, 10, 4) == 6 && vt_scroll(2, 6, 10, 4) ==
	    2 && vt_scroll(5, 3, 10, 4) == 3 && vt_scroll(1, 3, 3, 10) == 0 &&
	    vt_scroll(0, 0, 0, 4) == 0 && vt_scroll(3, 0, 10, 0) == 0,
	    "scroll: down to it, up to it, still, fewer rows than room");

	/*
	 * Three frames: four rows on 60 by 7, the second selected, an
	 * action's line; five rows on 40 by 4, the last selected, scrolled
	 * to it, each line cut at 40; a 32 long name on 80 by 4, cut, its
	 * uptime whole.
	 */
	n1 = vt_screen(scr, sizeof(scr), v, 4, 1, 0, 60, 7, "rss",
	    "t1: powerdown");
	n2 = n1 < 0 ? -1 : vt_screen(scr + n1, sizeof(scr) - (size_t)n1, v,
	    5, 4, vt_scroll(4, 0, 5, 2), 40, 4, "rss", "u start  d stop  r restart"
	    "  c console  q quit");
	n3 = n2 < 0 ? -1 : vt_screen(scr + n1 + n2, sizeof(scr) -
	    (size_t)(n1 + n2), lv, 2, 0, 0, 80, 4, "rss", "t1: start");
	len = slurp(TEST_DIR "/test_vm_top.screen", fix, sizeof(fix));
	/* VM_TOP_SCREEN=file: the frames written there, a new fixture. */
	if ((out = getenv("VM_TOP_SCREEN")) != NULL && n3 >= 0 &&
	    (f = fopen(out, "w")) != NULL) {
		(void)fwrite(scr, 1, (size_t)(n1 + n2 + n3), f);
		(void)fclose(f);
	}
	tally_check(n1 > 0 && n2 > 0 && n3 > 0 && len == n1 + n2 + n3 &&
	    memcmp(scr, fix, (size_t)len) == 0,
	    "screen: three frames, byte for byte as test_vm_top.screen "
	    "(%zd + %zd + %zd, the fixture %ld)", n1, n2, n3, len);
	tally_check(vt_screen(scr, 16, v, 4, 0, 0, 60, 7, "rss", "") == -1 &&
	    vt_screen_cap(60, 7) >= (size_t)n1, "screen: short room "
	    "refused, its room enough");

	return (tally_done());
}
