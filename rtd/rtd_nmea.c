/*
 * rtd_nmea.c -- NMEA 0183 RMC/GGA/GSV/GSA parsing
 */

#include "rtd.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NMEA_MAX_FIELDS 24

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

/* ddmm.mmmm (or dddmm.mmmm) plus hemisphere to signed degrees */
static bool parse_coord(const char *v, const char *hemi, double *out)
{
	if (!v[0] || !hemi[0])
		return false;
	char *end;
	double raw = strtod(v, &end);
	if (end == v)
		return false;
	int deg = (int)(raw / 100.0);
	double d = deg + (raw - deg * 100.0) / 60.0;
	if (hemi[0] == 'S' || hemi[0] == 'W')
		d = -d;
	*out = d;
	return true;
}

static bool parse_time(const char *v, rtd_fix_t *fix)
{
	if (strlen(v) < 6)
		return false;
	for (int i = 0; i < 6; i++)
		if (v[i] < '0' || v[i] > '9')
			return false;
	fix->hour = (v[0] - '0') * 10 + (v[1] - '0');
	fix->min = (v[2] - '0') * 10 + (v[3] - '0');
	fix->sec = strtod(v + 4, NULL);
	fix->have_time = true;
	return true;
}

static bool parse_date(const char *v, rtd_fix_t *fix)
{
	if (strlen(v) != 6)
		return false;
	for (int i = 0; i < 6; i++)
		if (v[i] < '0' || v[i] > '9')
			return false;
	fix->day = (v[0] - '0') * 10 + (v[1] - '0');
	fix->mon = (v[2] - '0') * 10 + (v[3] - '0');
	/* Receivers that never saw the sky report 1980 epochs: 06 01 80 */
	int yy = (v[4] - '0') * 10 + (v[5] - '0');
	fix->year = yy >= 80 ? 1900 + yy : 2000 + yy;
	fix->have_date = true;
	return true;
}

/* Whole decimal field within [lo, hi]; empty, signed junk or out of range is false */
static bool field_int(const char *s, int lo, int hi, int *out)
{
	bool neg = *s == '-';
	if (neg)
		s++;
	if (!*s || strlen(s) > 4)
		return false;
	int v = 0;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return false;
		v = v * 10 + (*s - '0');
	}
	if (neg)
		v = -v;
	if (v < lo || v > hi)
		return false;
	*out = v;
	return true;
}

static int talker_sys(const char *t)
{
	if (t[0] == 'B' && t[1] == 'D') /* the pre-4.10 BeiDou talker */
		return RTD_SYS_BEIDOU;
	if (t[0] != 'G')
		return RTD_SYS_UNKNOWN;
	switch (t[1]) {
	case 'P':
		return RTD_SYS_GPS;
	case 'L':
		return RTD_SYS_GLONASS;
	case 'A':
		return RTD_SYS_GALILEO;
	case 'B':
		return RTD_SYS_BEIDOU;
	case 'Q':
		return RTD_SYS_QZSS;
	}
	return RTD_SYS_UNKNOWN; /* GN: the sentence does not say */
}

const char *rtd_sys_name(int sys)
{
	static const char *const names[] = {"GPS", "GLONASS", "Galileo", "BeiDou", "QZSS"};
	return sys >= 0 && sys < RTD_SYS_UNKNOWN ? names[sys] : "?";
}

static bool stale(int64_t now_us, int64_t then_us)
{
	return now_us - then_us > RTD_SKY_STALE_US;
}

static void sky_entry(rtd_sat_t *s, int sys, char **f)
{
	int v;
	s->sys = (uint8_t)sys;
	s->used = false;
	s->el = field_int(f[1], -90, 90, &v) ? (int16_t)v : RTD_SKY_NA;
	s->az = field_int(f[2], 0, 360, &v) ? (int16_t)(v % 360) : RTD_SKY_NA;
	s->snr = field_int(f[3], 0, 99, &v) ? (int16_t)v : RTD_SKY_NA;
}

/* $--GSV,total,msg,in_view,{prn,el,az,snr}x1..4[,signal id] */
static void parse_gsv(rtd_sky_t *sky, const char *talker, char **f, int n, int64_t now_us)
{
	int total, msg, sig = 0, nf = n - 4;
	if (n < 4 || !field_int(f[1], 1, 9, &total) || !field_int(f[2], 1, 9, &msg) || msg > total)
		return;
	if (nf % 4 == 1) { /* NMEA 4.10 appends the signal id */
		if (f[n - 1][0] && !f[n - 1][1] && hexval(f[n - 1][0]) >= 0)
			sig = hexval(f[n - 1][0]);
		nf--;
	}
	sky->seen_gsv = true;

	rtd_sky_slot_t *slot = NULL, *spare = NULL;
	for (int i = 0; i < RTD_SKY_SLOTS; i++) {
		rtd_sky_slot_t *c = &sky->gsv[i];
		if (c->talker[0] == talker[0] && c->talker[1] == talker[1] && c->sig == sig) {
			slot = c;
			break;
		}
		if (!spare && (!c->talker[0] || stale(now_us, c->touched_us)))
			spare = c;
	}
	if (!slot) {
		if (!spare)
			return;
		memset(spare, 0, sizeof(*spare));
		spare->talker[0] = talker[0];
		spare->talker[1] = talker[1];
		spare->sig = (uint8_t)sig;
		slot = spare;
	}
	slot->touched_us = now_us;

	if (msg == 1) {
		slot->pend_n = 0;
		slot->pend_next = 1;
	}
	if (msg != slot->pend_next) { /* lost sentence, or the set began before we listened */
		slot->pend_next = 0;
		return;
	}
	int sys = talker_sys(talker);
	for (int i = 0; i + 4 <= nf; i += 4) {
		int prn;
		if (!field_int(f[4 + i], 1, 255, &prn) || slot->pend_n >= RTD_SKY_SLOT_SATS)
			continue;
		rtd_sat_t *s = &slot->pend[slot->pend_n++];
		sky_entry(s, sys, f + 4 + i);
		s->prn = (uint8_t)prn;
	}
	if (msg < total) {
		slot->pend_next = (uint8_t)(msg + 1);
		return;
	}
	slot->pend_next = 0;
	memcpy(slot->sat, slot->pend, slot->pend_n * sizeof(slot->pend[0]));
	slot->n = slot->pend_n;
	slot->live = true;
	slot->updated_us = now_us;
}

/* $--GSA,mode,fix,prn x12,pdop,hdop,vdop[,system id] */
static void parse_gsa(rtd_sky_t *sky, const char *talker, char **f, int n, int64_t now_us)
{
	if (n < 18)
		return;
	int sysid = 0, v;
	if (n >= 19 && f[18][0] && hexval(f[18][0]) >= 0 && !f[18][1])
		sysid = hexval(f[18][0]);
	if (sysid > 5)
		return; /* a system we have no name for */

	if (field_int(f[2], 1, 3, &v)) {
		sky->gsa_fix = v;
		sky->pdop = f[15][0] ? strtod(f[15], NULL) : 0.0;
		sky->hdop = f[16][0] ? strtod(f[16], NULL) : 0.0;
		sky->vdop = f[17][0] ? strtod(f[17], NULL) : 0.0;
		sky->gsa_us = now_us;
	}

	rtd_used_slot_t *slot = NULL, *spare = NULL;
	for (int i = 0; i < RTD_SKY_USED_SLOTS; i++) {
		rtd_used_slot_t *c = &sky->gsa[i];
		if (c->talker[0] == talker[0] && c->talker[1] == talker[1] && c->sysid == sysid) {
			slot = c;
			break;
		}
		if (!spare && (!c->talker[0] || stale(now_us, c->updated_us)))
			spare = c;
	}
	if (!slot) {
		if (!spare)
			return;
		memset(spare, 0, sizeof(*spare));
		spare->talker[0] = talker[0];
		spare->talker[1] = talker[1];
		spare->sysid = (uint8_t)sysid;
		slot = spare;
	}
	/* A receiver without system ids sends one GN sentence per system in a
	 * burst; sentences of one burst add up, the next burst replaces them. */
	if (!slot->live || slot->updated_us != now_us)
		slot->n = 0;
	slot->live = true;
	slot->updated_us = now_us;

	int sys = sysid ? sysid - 1 : talker_sys(talker);
	for (int i = 3; i < 15; i++) {
		int prn;
		if (!field_int(f[i], 1, 255, &prn) || slot->n >= RTD_SKY_USED_MAX)
			continue;
		slot->used[slot->n].sys = (uint8_t)sys;
		slot->used[slot->n].prn = (uint8_t)prn;
		slot->n++;
	}
}

static bool sat_used(const rtd_sky_t *sky, const rtd_sat_t *s, int64_t now_us)
{
	for (int i = 0; i < RTD_SKY_USED_SLOTS; i++) {
		const rtd_used_slot_t *g = &sky->gsa[i];
		if (!g->live || stale(now_us, g->updated_us))
			continue;
		for (int j = 0; j < g->n; j++) {
			const rtd_used_t *u = &g->used[j];
			if (u->prn == s->prn && (u->sys == RTD_SYS_UNKNOWN ||
						 s->sys == RTD_SYS_UNKNOWN || u->sys == s->sys))
				return true;
		}
	}
	return false;
}

int rtd_sky_get(const rtd_fix_t *fix, int64_t now_us, rtd_sat_t *out, int max)
{
	const rtd_sky_t *sky = &fix->sky;
	if (!sky->seen_gsv)
		return -1;
	int n = 0;
	for (int i = 0; i < RTD_SKY_SLOTS; i++) {
		const rtd_sky_slot_t *g = &sky->gsv[i];
		if (!g->live || stale(now_us, g->updated_us))
			continue;
		for (int j = 0; j < g->n; j++) {
			const rtd_sat_t *s = &g->sat[j];
			int k = 0;
			while (k < n && !(out[k].sys == s->sys && out[k].prn == s->prn))
				k++;
			if (k < n) { /* on a second signal: keep the stronger */
				if (s->snr > out[k].snr)
					out[k].snr = s->snr;
				if (out[k].el == RTD_SKY_NA)
					out[k].el = s->el;
				if (out[k].az == RTD_SKY_NA)
					out[k].az = s->az;
			} else if (n < max && n < RTD_SKY_MAX) {
				out[n++] = *s;
			}
		}
	}
	for (int i = 0; i < n; i++)
		out[i].used = sat_used(sky, &out[i], now_us);
	for (int i = 1; i < n; i++) { /* insertion sort: n is at most 64 */
		rtd_sat_t t = out[i];
		int k = i;
		while (k > 0 && (out[k - 1].sys > t.sys ||
				 (out[k - 1].sys == t.sys && out[k - 1].prn > t.prn))) {
			out[k] = out[k - 1];
			k--;
		}
		out[k] = t;
	}
	return n;
}

int rtd_sky_dops(const rtd_fix_t *fix, int64_t now_us, double *pdop, double *hdop, double *vdop)
{
	const rtd_sky_t *sky = &fix->sky;
	if (!sky->gsa_fix || stale(now_us, sky->gsa_us))
		return 0;
	*pdop = sky->pdop;
	*hdop = sky->hdop;
	*vdop = sky->vdop;
	return sky->gsa_fix;
}

int rtd_nmea_parse(const char *line, rtd_fix_t *fix)
{
	return rtd_nmea_parse_at(line, fix, 0);
}

int rtd_nmea_parse_at(const char *line, rtd_fix_t *fix, int64_t now_us)
{
	char buf[128];
	if (line[0] != '$')
		return RTD_NMEA_BAD;
	size_t len = strcspn(line, "\r\n");
	if (len >= sizeof(buf) || len < 7)
		return RTD_NMEA_BAD;
	memcpy(buf, line, len);
	buf[len] = '\0';

	char *star = strchr(buf, '*');
	if (!star || star[1] == '\0' || star[2] == '\0')
		return RTD_NMEA_BAD;
	int hi = hexval(star[1]), lo = hexval(star[2]);
	if (hi < 0 || lo < 0)
		return RTD_NMEA_BAD;
	unsigned sum = 0;
	for (const char *p = buf + 1; p < star; p++)
		sum ^= (unsigned char)*p;
	if (sum != (unsigned)(hi << 4 | lo))
		return RTD_NMEA_BAD;
	*star = '\0';

	/* Split keeping empty fields (strtok would merge them) */
	char *f[NMEA_MAX_FIELDS];
	int n = 0;
	char *p = buf + 1;
	while (n < NMEA_MAX_FIELDS) {
		f[n++] = p;
		char *c = strchr(p, ',');
		if (!c)
			break;
		*c = '\0';
		p = c + 1;
	}
	if (strlen(f[0]) != 5)
		return RTD_NMEA_OTHER;
	const char *type = f[0] + 2; /* skip the talker (GP, GN, GL, ...) */

	if (strcmp(type, "RMC") == 0 && n >= 10) {
		parse_time(f[1], fix);
		fix->valid = f[2][0] == 'A';
		double lat, lon;
		if (parse_coord(f[3], f[4], &lat) && parse_coord(f[5], f[6], &lon)) {
			fix->lat = lat;
			fix->lon = lon;
		}
		fix->speed_kn = f[7][0] ? strtod(f[7], NULL) : 0.0;
		if (f[8][0])
			fix->course_deg = strtod(f[8], NULL);
		parse_date(f[9], fix);
		return RTD_NMEA_RMC;
	}

	if (strcmp(type, "GGA") == 0 && n >= 10) {
		fix->quality = atoi(f[6]);
		fix->sats = atoi(f[7]);
		fix->hdop = f[8][0] ? strtod(f[8], NULL) : 0.0;
		fix->alt_m = f[9][0] ? strtod(f[9], NULL) : 0.0;
		return RTD_NMEA_GGA;
	}

	if (strcmp(type, "GSV") == 0 && n >= 4) {
		parse_gsv(&fix->sky, f[0], f, n, now_us);
		return RTD_NMEA_GSV;
	}

	if (strcmp(type, "GSA") == 0 && n >= 18) {
		parse_gsa(&fix->sky, f[0], f, n, now_us);
		return RTD_NMEA_GSA;
	}

	return RTD_NMEA_OTHER;
}

int64_t rtd_fix_utc_us(const rtd_fix_t *fix)
{
	if (!fix->have_time || !fix->have_date || fix->year < 2000)
		return 0;
	struct tm tm = {
		.tm_year = fix->year - 1900,
		.tm_mon = fix->mon - 1,
		.tm_mday = fix->day,
		.tm_hour = fix->hour,
		.tm_min = fix->min,
		.tm_sec = (int)fix->sec,
	};
	time_t t = timegm(&tm);
	if (t == (time_t)-1)
		return 0;
	return (int64_t)t * 1000000 + (int64_t)((fix->sec - (int)fix->sec) * 1e6);
}
