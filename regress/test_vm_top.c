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
 * vm_qmp.c and libcompat's humanize_number alone: fake /proc/<pid>/stat
 * and status, two query-blockstats replies (test_vm_top.blockstats: one
 * qemu's own, its device and its parent's file; the same a second on,
 * its counters moved), the CPU% and the rates worked out from them, the
 * rows written, two frames byte for byte against test_vm_top.screen,
 * and the keys made of the terminal's bytes (vt_key): a bare Esc, the
 * arrows, sequences not arrows, one cut short.
 */

#include "installer/vm.h"
#include "lib/libcompat/humanize_number.h"
#include "tally.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
	struct vt_view	v[5];
	uint64_t	cpu0, cpu1, start, rss, rd0, wr0, rd1, wr1;
	FILE		*f;
	char		row[256], *nl;
	const char	*out;
	ssize_t		n1, n2;
	long		len;
	int64_t		up;

	tally_plan(27);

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

	/* The rows. */
	v[0] = (struct vt_view){ "t1", VM_UP, 1000, 1572864LL * 1024,
	    1572864, 348160, 3725 };
	v[1] = (struct vt_view){ "forge", VM_TEMP, 3, 348160, 0, 900, 45 };
	v[2] = (struct vt_view){ "dirty-1", VM_DOWN, -1, -1, -1, -1, -1 };
	v[3] = (struct vt_view){ "web", VM_UP, 15000, 2048, -1, -1, 200000 };
	v[4] = (struct vt_view){ "zz", VM_DOWN, -1, -1, -1, -1, -1 };
	vt_header(row, sizeof(row), 7);
	tally_check(strcmp(row, "name    state  cpu%  rss  read/s write/s "
	    "uptime") == 0, "header: [%s]", row);
	vt_row(row, sizeof(row), &v[0], 7);
	tally_check(strcmp(row, "t1      up    100.0 1.5G    1.5M    340K "
	    "1h2m") == 0, "row up: [%s]", row);
	vt_row(row, sizeof(row), &v[1], 7);
	tally_check(strcmp(row, "forge   temp    0.3 340K      0B    900B "
	    "45s") == 0, "row temp: [%s]", row);
	vt_row(row, sizeof(row), &v[2], 7);
	tally_check(strcmp(row, "dirty-1 down      -    -       -       - "
	    "-") == 0, "row down, its QMP silent: '-' [%s]", row);
	vt_row(row, sizeof(row), &v[3], 7);
	tally_check(strcmp(row, "web     up     1500 2.0K       -       - "
	    "2d7h") == 0, "row past 1000%%, its disk '-': [%s]", row);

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
	 * Two frames: four rows on 60 by 7, the second selected, an
	 * action's line; five rows on 40 by 4, the last selected, scrolled
	 * to it, each line cut at 40.
	 */
	n1 = vt_screen(scr, sizeof(scr), v, 4, 1, 0, 60, 7, "t1: powerdown");
	n2 = n1 < 0 ? -1 : vt_screen(scr + n1, sizeof(scr) - (size_t)n1, v,
	    5, 4, vt_scroll(4, 0, 5, 2), 40, 4, "u start  d stop  r restart"
	    "  c console  q quit");
	len = slurp(TEST_DIR "/test_vm_top.screen", fix, sizeof(fix));
	/* VM_TOP_SCREEN=file: the frames written there, a new fixture. */
	if ((out = getenv("VM_TOP_SCREEN")) != NULL && n2 >= 0 &&
	    (f = fopen(out, "w")) != NULL) {
		(void)fwrite(scr, 1, (size_t)(n1 + n2), f);
		(void)fclose(f);
	}
	tally_check(n1 > 0 && n2 > 0 && len == n1 + n2 &&
	    memcmp(scr, fix, (size_t)len) == 0,
	    "screen: two frames, byte for byte as test_vm_top.screen "
	    "(%zd + %zd, the fixture %ld)", n1, n2, len);
	tally_check(vt_screen(scr, 16, v, 4, 0, 0, 60, 7, "") == -1 &&
	    vt_screen_cap(60, 7) >= (size_t)n1, "screen: short room "
	    "refused, its room enough");

	return (tally_done());
}
