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
 * wl_f8.c -- F8 machine's words (wl_f8.h): a label and its value a line,
 * the label 13 wide, two spaces past the longest, after the row's mark.
 */

#include "bin/swm-wl/wl_f8.h"
#include "bin/swm-wl/wl_f11.h"		/* panel_gib */
#include "lib/libcompat/strl.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define ROW		"%c %-13s%s"		/* mark, label, value */
#define SENS_ROW	"%c %-13s%-13.11s%s"	/* mark, label, name, values */
#define READ_ROW	"  %-16s%s"		/* a sensor opened: a reading */

/* The head's lines, in order; a battery's only when there is one. */
enum head {
	H_CPU, H_USE, H_THREADS, H_TEMP, H_GAP1, H_MEM, H_SWAP, H_GAP2,
	H_BAT, H_POWER, H_GAP3, H_UP, H_GAP4
};
_Static_assert(F8_L_USE == H_USE + 1 && F8_L_THREADS == H_THREADS + 1 &&
    F8_L_TEMP == H_TEMP + 1 && F8_L_MEM == H_MEM + 1,
    "the graphs' lines are the head's");

static bool
has_battery(const struct f8_head *h)
{
	return (h->bat != NULL && h->bat->pct >= 0);
}

/*
 * Head line idx's kind; -1 past them.  A battery's two lines always
 * together, its use "-" when not known: the list under them never moves
 * when the monitor first reads the draw.
 */
static int
head_kind(const struct f8_head *h, int idx)
{
	int	k;

	if (idx < 1)
		return (-1);
	k = idx - 1;
	if (k >= H_BAT && !has_battery(h))
		k += H_GAP3 - H_BAT + 1;
	return (k <= H_GAP4 ? k : -1);
}

int
f8_head_lines(const struct f8_head *h)
{
	int	n;

	for (n = 1; head_kind(h, n + 1) >= 0; n++)
		;
	return (n);
}

/* min minutes as "3 h 41 min", "41 min". */
static void
span(char *buf, size_t len, long long min)
{
	if (min >= 60)
		(void)snprintf(buf, len, "%lld h %lld min", min / 60,
		    min % 60);
	else
		(void)snprintf(buf, len, "%lld min", min);
}

/*
 * s without its marks and parentheses, for the screen: "Intel(R)
 * Core(TM)" is "Intel Core", "Foo (bar)" is "Foo bar".
 */
static const char *
no_marks(char *buf, size_t len, const char *s)
{
	static const char	*mark[] = { "(R)", "(r)", "(TM)", "(tm)",
				    "(C)", "(c)" };
	const size_t		 n = sizeof(mark) / sizeof(mark[0]);
	size_t			 i, o = 0, m;

	for (i = 0; s[i] != '\0' && o + 1 < len; i++) {
		for (m = 0; m < n; m++)
			if (strncmp(s + i, mark[m], strlen(mark[m])) == 0)
				break;
		if (m < n)
			i += strlen(mark[m]) - 1;
		else if (s[i] != '(' && s[i] != ')')
			buf[o++] = s[i];
	}
	while (o > 0 && buf[o - 1] == ' ')
		o--;
	buf[o] = '\0';
	return (buf);
}

/* The battery's value: its charge, then what it does. */
static void
battery(char *buf, size_t len, const struct helper_power *p)
{
	char		 t[32];
	const char	*s = p->status;

	if (strcmp(s, "Discharging") == 0 && p->min >= 0) {
		span(t, sizeof(t), p->min);
		(void)snprintf(buf, len, "%d %%, %s left", (int)p->pct, t);
	} else if (strcmp(s, "Charging") == 0 && p->min >= 0) {
		span(t, sizeof(t), p->min);
		(void)snprintf(buf, len, "%d %%, charging, %s to full",
		    (int)p->pct, t);
	} else if (strcmp(s, "Charging") == 0)
		(void)snprintf(buf, len, "%d %%, charging", (int)p->pct);
	else if (strcmp(s, "Full") == 0)
		(void)snprintf(buf, len, "%d %%, full", (int)p->pct);
	else if (strcmp(s, "Not charging") == 0)
		(void)snprintf(buf, len, "%d %%, not charging", (int)p->pct);
	else
		(void)snprintf(buf, len, "%d %%", (int)p->pct);
}

/* The battery's draw while it discharges, "6.2 W"; else "-". */
static void
battery_use(char *buf, size_t len, const struct helper_power *p)
{
	if (p->mw < 0 || strcmp(p->status, "Discharging") != 0)
		(void)snprintf(buf, len, "-");
	else
		(void)snprintf(buf, len, "%lld.%lld W", (long long)p->mw / 1000,
		    (long long)p->mw % 1000 / 100);
}

/* s seconds up as "2 days 4 h", "4 h 12 min", "13 min". */
static void
uptime(char *buf, size_t len, long long s)
{
	long long	d = s / 86400, h = s % 86400 / 3600, m = s % 3600 / 60;

	if (d > 0)
		(void)snprintf(buf, len, "%lld day%s %lld h", d,
		    d == 1 ? "" : "s", h);
	else if (h > 0)
		(void)snprintf(buf, len, "%lld h %lld min", h, m);
	else
		(void)snprintf(buf, len, "%lld min", m);
}

/* "3.1 GiB of 15.4 GiB used"; "-" when either is not read. */
static void
used_of(char *buf, size_t len, long long used, long long total)
{
	char	b[32], c[32];

	if (used < 0 || total < 0)
		(void)snprintf(buf, len, "-");
	else
		(void)snprintf(buf, len, "%s of %s used",
		    panel_gib(b, sizeof(b), used),
		    panel_gib(c, sizeof(c), total));
}

void
f8_head_line(char *raw, size_t len, const struct f8_head *h, int idx)
{
	char	a[128];

	raw[0] = '\0';
	switch (head_kind(h, idx)) {
	case H_CPU:
		(void)no_marks(a, sizeof(a), h->model);
		if (a[0] != '\0')
			(void)snprintf(raw, len, "  %-13s%.60s, %ld threads",
			    "cpu", a, h->cpus);
		else
			(void)snprintf(raw, len, "  %-13s%ld threads", "cpu",
			    h->cpus);
		break;
	case H_USE:
		if (h->use == F8_NONE)
			(void)snprintf(a, sizeof(a), "-");
		else
			(void)snprintf(a, sizeof(a), "%d %%",
			    (h->use + 5) / 10);
		(void)snprintf(raw, len, ROW, ' ', "cpu use", a);
		break;
	case H_THREADS:
		(void)snprintf(raw, len, ROW, ' ', "threads", "");
		break;
	case H_TEMP:
		if (h->temp == F8_NONE)
			(void)snprintf(a, sizeof(a), "no cpu sensor");
		else
			(void)snprintf(a, sizeof(a), "%d C",
			    (h->temp + 5) / 10);
		(void)snprintf(raw, len, ROW, ' ', "temperature", a);
		break;
	case H_MEM:
		used_of(a, sizeof(a), h->mem < 0 || h->avail < 0 ? F8_NONE :
		    h->mem - h->avail, h->mem);
		(void)snprintf(raw, len, ROW, ' ', "memory", a);
		break;
	case H_SWAP:
		if (h->swap <= 0)
			(void)snprintf(a, sizeof(a), "none");
		else
			used_of(a, sizeof(a), h->swap_free < 0 ? F8_NONE :
			    h->swap - h->swap_free, h->swap);
		(void)snprintf(raw, len, ROW, ' ', "swap", a);
		break;
	case H_BAT:
		battery(a, sizeof(a), h->bat);
		(void)snprintf(raw, len, ROW, ' ', "battery", a);
		break;
	case H_POWER:
		battery_use(a, sizeof(a), h->bat);
		(void)snprintf(raw, len, ROW, ' ', "battery use", a);
		break;
	case H_UP:
		if (h->up < 0)
			(void)snprintf(a, sizeof(a), "-");
		else
			uptime(a, sizeof(a), h->up);
		(void)snprintf(raw, len, ROW, ' ', "uptime", a);
		break;
	default:
		break;
	}
}

void
f8_sensors_rows(struct f8_sensors *s, const struct helper_sensor_status *ss)
{
	uint32_t	i;

	s->ss = ss;
	s->n = 0;
	if (ss == NULL)
		return;
	for (i = 0; i < ss->n && i < HELPER_SENSORS; i++)
		if (i == 0 || ss->s[i].hwmon != ss->s[i - 1].hwmon)
			s->first[s->n++] = i;
}

uint32_t
f8_drills(const struct f8_sensors *s)
{
	return (s->ss == NULL ? 0 : s->n);
}

/* Row r's readings: from first to end. */
static uint32_t
row_end(const struct f8_sensors *s, uint32_t r)
{
	return (r + 1 < s->n ? s->first[r + 1] : s->ss->n);
}

/*
 * A hwmon driver's name as F8 words it: what it reads, a cpu's, a
 * disk's, a GPU's, the mainboard's (an EC, a Super I/O chip), a
 * laptop's fans; NULL for a name not here.  A prefix: "iwlwifi_1" is
 * Wi-Fi, "nct6775" board.
 */
static const char *
driver_word(const char *name)
{
	static const char	*word[][2] = {
		{ "coretemp", "cpu" }, { "k10temp", "cpu" },
		{ "zenpower", "cpu" }, { "cpu_thermal", "cpu" },
		{ "nvme", "disk" }, { "drivetemp", "disk" },
		{ "amdgpu", "gpu" }, { "radeon", "gpu" },
		{ "nouveau", "gpu" }, { "i915", "gpu" }, { "xe", "gpu" },
		{ "iwlwifi", "Wi-Fi" }, { "ath1", "Wi-Fi" },
		{ "mt79", "Wi-Fi" }, { "rtw", "Wi-Fi" }, { "brcm", "Wi-Fi" },
		{ "r8169", "network" }, { "igc", "network" },
		{ "acpitz", "board" }, { "nuc_ec", "board" },
		{ "nct6", "board" }, { "it87", "board" }, { "f71", "board" },
		{ "w83", "board" }, { "sch56", "board" },
		{ "asus_ec", "board" }, { "dell_smm", "fans" },
		{ "thinkpad", "fans" }, { "acpi_fan", "fans" },
		{ "pwmfan", "fans" }, { "gpio_fan", "fans" },
		{ "spd5118", "memory" }, { "jc42", "memory" },
		{ "pch_", "chipset" }, { "ucsi", "usb-c" },
		{ "BAT", "battery" }
	};
	size_t			 i;

	for (i = 0; i < sizeof(word) / sizeof(word[0]); i++)
		if (strncmp(name, word[i][0], strlen(word[i][0])) == 0)
			return (word[i][1]);
	return (NULL);
}

bool
f8_cpu_hwmon(const char *name)
{
	const char	*w = driver_word(name);

	return (w != NULL && strcmp(w, "cpu") == 0);
}

/*
 * A hwmon's name as F8 words it into buf: driver_word's; RAPL's zones
 * together "power"; else the kernel's, without parentheses.
 */
static const char *
hwmon_word(char *buf, size_t len, const struct helper_sensor *r)
{
	const char	*w;

	if (r->hwmon == HELPER_SENSOR_POWERCAP)
		return ("power");
	if ((w = driver_word(r->name)) != NULL)
		return (w);
	return (no_marks(buf, len, r->name));
}

/*
 * A RAPL zone's name as F8 words it: its client CPU's uncore is its GPU,
 * psys the whole platform; a name not here as the kernel has it.
 */
static const char *
rapl_word(const char *zone)
{
	static const char	*word[][2] = { { "package-0", "package" },
				    { "uncore", "gpu" }, { "psys", "system" },
				    { "dram", "memory" } };
	size_t			 i;

	for (i = 0; i < sizeof(word) / sizeof(word[0]); i++)
		if (strcmp(zone, word[i][0]) == 0)
			return (word[i][1]);
	return (zone);
}

/* Each kind's word and unit; the monitor sends no other kind. */
static const char	*kind_word[HELPER_SENSOR_KINDS] = { "fan",
			    "temperature", "voltage", "current", "power" };
static const char	*kind_unit[HELPER_SENSOR_KINDS] = { "rpm", "C", "V",
			    "A", "W" };

/*
 * A reading in its kind's words: rpm, whole degrees, volts and amps to a
 * hundredth, watts to a tenth; "-" for one not read or past them, and
 * for a temperature under 20 K, a firmware's junk (an ACPI zone's _TMP
 * of 10 K on a NUC11).
 */
static void
reading(char *buf, size_t len, uint32_t kind, int64_t v)
{
	static const int	 div[HELPER_SENSOR_KINDS] = { 1, 1000, 1000,
				    1000, 1000000 };
	static const int	 dec[HELPER_SENSOR_KINDS] = { 1, 1, 100, 100,
				    10 };
	long long		 a, q, r;

	a = v < 0 ? -(long long)(v + 1) + 1 : (long long)v;
	if (v <= HELPER_SENSOR_ASLEEP || a > LLONG_MAX / 100 ||
	    (kind == HELPER_SENSOR_TEMP && v < -253150)) {
		(void)snprintf(buf, len, "-");
		return;
	}
	/* Rounded to the last digit shown, half away from zero. */
	a = (a * dec[kind] + div[kind] / 2) / div[kind];
	q = a / dec[kind];
	r = a % dec[kind];
	if (dec[kind] == 1)
		(void)snprintf(buf, len, "%s%lld", v < 0 ? "-" : "", q);
	else
		(void)snprintf(buf, len, "%s%lld.%0*lld", v < 0 ? "-" : "",
		    q, dec[kind] == 100 ? 2 : 1, r);
}

/*
 * Row r's readings: each kind's word, its readings, its unit,
 * "fan 1317 rpm  temperature 73 57 C"; RAPL's each its zone's word and
 * its unit, "package 4.1 W  core 0.5 W"; a hwmon asleep that word alone.
 */
static void
readings(char *buf, size_t len, const struct f8_sensors *s, uint32_t r)
{
	const struct helper_sensor	*x;
	char				 v[32];
	size_t				 o = 0;
	uint32_t			 i, b = s->first[r];
	uint32_t			 end = row_end(s, r);
	bool				 rapl;

	buf[0] = '\0';
	rapl = s->ss->s[b].hwmon == HELPER_SENSOR_POWERCAP;
	if (s->ss->s[b].value == HELPER_SENSOR_ASLEEP) {
		(void)strlcpy(buf, "asleep", len);
		return;
	}
	for (i = b; i < end && o < len; i++) {
		x = &s->ss->s[i];
		if (rapl)
			o += (size_t)snprintf(buf + o, len - o, "%s%s",
			    i == b ? "" : "  ", rapl_word(x->name));
		else if (i == b || x->kind != x[-1].kind)
			o += (size_t)snprintf(buf + o, len - o, "%s%s",
			    i == b ? "" : "  ", kind_word[x->kind]);
		reading(v, sizeof(v), x->kind, x->value);
		if (o < len)
			o += (size_t)snprintf(buf + o, len - o, " %s", v);
		if (o < len && (rapl || i + 1 == end ||
		    x[1].kind != x->kind))
			o += (size_t)snprintf(buf + o, len - o, " %s",
			    kind_unit[x->kind]);
	}
}

/* The sensors' rows: at least one, its words why when none. */
static int
sensor_rows(const struct f8_sensors *s)
{
	return (s->ss == NULL || s->n == 0 ? 1 : (int)s->n);
}

/* The firmware's rows: at least one. */
static int
fw_rows(const struct helper_fw_status *fw)
{
	return (fw == NULL || fw->n == 0 ? 1 : (int)fw->n);
}

int
f8_list_lines(const struct f8_sensors *s, const struct helper_fw_status *fw)
{
	return (sensor_rows(s) + 1 + fw_rows(fw));
}

void
f8_list_line(char *raw, size_t len, const struct f8_sensors *s,
    const struct helper_fw_status *fw, int idx)
{
	char		 v[PANEL_BOX_COLS * 3], w[HELPER_SENSOR_NAME];
	char		 what[HELPER_FW_WHAT], ver[HELPER_FW_VER];
	char		 about[HELPER_FW_ABOUT];
	uint32_t	 i;

	raw[0] = '\0';
	if (idx < 0)
		return;
	if (idx < sensor_rows(s)) {
		if (s->ss == NULL)
			(void)snprintf(raw, len, ROW, ' ', "sensors",
			    "not read: no answer");
		else if (s->n == 0)
			(void)snprintf(raw, len, ROW, ' ', "sensors", "none");
		else {
			readings(v, sizeof(v), s, (uint32_t)idx);
			(void)snprintf(raw, len, SENS_ROW, PANEL_DRILL,
			    idx == 0 ? "sensors" : "", hwmon_word(w,
			    sizeof(w), &s->ss->s[s->first[idx]]), v);
		}
		return;
	}
	idx -= sensor_rows(s) + 1;
	if (idx < 0)
		return;
	i = (uint32_t)idx;
	if (fw == NULL) {
		if (i == 0)
			(void)snprintf(raw, len, ROW, ' ', "firmware",
			    "not read: no answer");
	} else if (fw->n == 0) {
		if (i == 0)
			(void)snprintf(raw, len, ROW, ' ', "firmware", "none");
	} else if (i < fw->n && i < HELPER_FWS)
		(void)snprintf(raw, len, "  %-13s%-13.11s%-28.39s %.40s",
		    i == 0 ? "firmware" : "",
		    no_marks(what, sizeof(what), fw->f[i].what),
		    no_marks(ver, sizeof(ver), fw->f[i].ver),
		    no_marks(about, sizeof(about), fw->f[i].about));
}

int
f8_sensor_lines(const struct f8_sensors *s, uint32_t r)
{
	const struct helper_sensor	*x;

	if (s->ss == NULL || r >= s->n)
		return (1);
	x = &s->ss->s[s->first[r]];
	if (x->value == HELPER_SENSOR_ASLEEP)
		return (F8_SENSOR_HEAD + 1);
	return (F8_SENSOR_HEAD + (int)(row_end(s, r) - s->first[r]));
}

void
f8_sensor_line(char *raw, size_t len, const struct f8_sensors *s,
    uint32_t r, int idx)
{
	const struct helper_sensor	*x;
	char				 l[48], v[32], w[HELPER_SENSOR_NAME];
	uint32_t			 i;

	raw[0] = '\0';
	if (s->ss == NULL || r >= s->n) {
		if (idx == 0)
			(void)snprintf(raw, len, READ_ROW, "sensor", "gone");
		return;
	}
	x = &s->ss->s[s->first[r]];
	if (idx == 0)
		(void)snprintf(raw, len, READ_ROW, "sensor",
		    hwmon_word(w, sizeof(w), x));
	else if (idx == 1)
		(void)snprintf(raw, len, READ_ROW, "driver",
		    x->hwmon == HELPER_SENSOR_POWERCAP ? "rapl" :
		    no_marks(w, sizeof(w), x->name));
	else if (idx >= F8_SENSOR_HEAD && x->value == HELPER_SENSOR_ASLEEP) {
		if (idx == F8_SENSOR_HEAD)
			(void)snprintf(raw, len, READ_ROW, "readings",
			    "asleep");
	} else if (idx >= F8_SENSOR_HEAD) {
		i = s->first[r] + (uint32_t)(idx - F8_SENSOR_HEAD);
		if (i >= row_end(s, r))
			return;
		x = &s->ss->s[i];
		if (x->hwmon == HELPER_SENSOR_POWERCAP)
			(void)strlcpy(l, rapl_word(x->name), sizeof(l));
		else
			(void)snprintf(l, sizeof(l), "%s %u",
			    kind_word[x->kind], x->chan);
		reading(v, sizeof(v), x->kind, x->value);
		(void)snprintf(v + strlen(v), sizeof(v) - strlen(v), " %s",
		    kind_unit[x->kind]);
		(void)snprintf(raw, len, READ_ROW, l, v);
	}
}

void
f8_view_reset(struct f8_view *v)
{
	memset(v, 0, sizeof(*v));
}

uint32_t
f8_view_row(const struct f8_view *v, const struct f8_over *o)
{
	const struct helper_sensor	*x;
	uint32_t			 r;

	for (r = 0; o->s->ss != NULL && r < o->s->n; r++) {
		x = &o->s->ss->s[o->s->first[r]];
		if (x->hwmon == v->open_hwmon &&
		    strcmp(x->name, v->open_name) == 0)
			return (r);
	}
	return (o->s->n);
}

int
f8_view_hold(const struct f8_view *v, const struct f8_over *o)
{
	return (v->opened ? F8_SENSOR_HEAD : o->head);
}

int
f8_view_skip(const struct f8_view *v)
{
	return (v->opened ? v->dtop : v->top);
}

int
f8_view_shown(const struct f8_view *v, const struct f8_over *o)
{
	int	n = o->body - f8_view_hold(v, o);

	return (n > 1 ? n : 1);
}

int
f8_view_scrolled(const struct f8_view *v, const struct f8_over *o)
{
	return (v->opened ? f8_sensor_lines(o->s, f8_view_row(v, o)) -
	    F8_SENSOR_HEAD : f8_list_lines(o->s, o->fw));
}

int
f8_view_lines(const struct f8_view *v, const struct f8_over *o)
{
	return (1 + (v->opened ? f8_sensor_lines(o->s, f8_view_row(v, o)) :
	    o->head + f8_list_lines(o->s, o->fw)));
}

bool
f8_view_sel_shown(const struct f8_view *v, const struct f8_over *o)
{
	return (!v->opened && v->sel < f8_drills(o->s) &&
	    (int)v->sel >= v->top &&
	    (int)v->sel < v->top + f8_view_shown(v, o));
}

int
f8_view_sel_line(const struct f8_view *v, const struct f8_over *o)
{
	return (f8_view_sel_shown(v, o) ? o->head + 1 + (int)v->sel : -1);
}

void
f8_view_clamp(struct f8_view *v, const struct f8_over *o)
{
	uint32_t	drills = f8_drills(o->s);
	int		shown = f8_view_shown(v, o);
	int		most = f8_view_scrolled(v, o) - shown;
	int		*top = v->opened ? &v->dtop : &v->top;

	if (*top > most)
		*top = most;
	if (*top < 0)
		*top = 0;
	if (v->opened)
		return;
	if (v->sel >= drills)
		v->sel = drills > 0 ? drills - 1 : 0;
	if (drills == 0 || f8_view_sel_shown(v, o) || v->top >= (int)drills)
		return;
	v->sel = (int)v->sel < v->top ? (uint32_t)v->top :
	    (uint32_t)(v->top + shown - 1);
	if (v->sel >= drills)
		v->sel = drills - 1;
}

const struct panel_keys *
f8_view_keys(const struct f8_view *v, const struct f8_over *o, int *state)
{
	*state = f8_view_scrolled(v, o) > f8_view_shown(v, o) ?
	    PANEL_S_SCROLLS : 0;
	if (v->opened) {
		*state |= PANEL_S_BACK;
		return (&f8_keys_open);
	}
	if (f8_view_sel_shown(v, o))
		*state |= PANEL_S_ROWS;
	return (&f8_keys_list);
}

enum f8_did
f8_view_key(struct f8_view *v, const struct f8_over *o, xkb_keysym_t sym)
{
	const struct helper_sensor	*x;
	enum f8_did			 did = F8_DID_MOVE;
	int				 page = f8_view_shown(v, o), d;

	d = sym == XKB_KEY_Up ? -1 : sym == XKB_KEY_Down ? 1 :
	    sym == XKB_KEY_Prior ? -page : sym == XKB_KEY_Next ? page : 0;
	if (v->opened) {
		if (d == 0)
			return (F8_DID_NOTHING);
		v->dtop += d;
	} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		if (!f8_view_sel_shown(v, o))
			return (F8_DID_NOTHING);
		x = &o->s->ss->s[o->s->first[v->sel]];
		v->opened = true;
		v->open_hwmon = x->hwmon;
		(void)strlcpy(v->open_name, x->name, sizeof(v->open_name));
		v->dtop = 0;
		did = F8_DID_OPEN;
	} else if ((d == -1 || d == 1) && f8_view_sel_shown(v, o) &&
	    (d < 0 ? v->sel > 0 : v->sel + 1 < f8_drills(o->s))) {
		v->sel = d < 0 ? v->sel - 1 : v->sel + 1;
		if ((int)v->sel < v->top)
			v->top = (int)v->sel;
		else if ((int)v->sel >= v->top + page)
			v->top = (int)v->sel - page + 1;
	} else if (d != 0)
		v->top += d;
	else
		return (F8_DID_NOTHING);
	f8_view_clamp(v, o);
	return (did);
}

static const struct panel_key	f8_list_key[] = {
	{ "Enter", "open", "open selected sensor: each reading on own line",
	    PANEL_S_ROWS },
};

static const char *const	f8_note[] = {
	"threads      one bar for each thread: its use in last second",
	"sensors      kernel sensor readings, every 5 s",
	"asleep       device powered down: no reading",
	"uptime       time since boot",
};

const struct panel_keys	f8_keys_list = { f8_list_key, 1, f8_note, 4,
			    PANEL_S_ROWS | PANEL_S_SCROLLS };
const struct panel_keys	f8_keys_open = { NULL, 0, NULL, 0,
			    PANEL_S_BACK | PANEL_S_SCROLLS };
