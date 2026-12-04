#include "greatest.h"
#include "rmr_gps.h"
#include "rmr_mux.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_out;
static uint32_t g_out_len;

static int out_write(const void *buf, uint32_t len, void *ctx)
{
	(void)ctx;
	uint8_t *p = realloc(g_out, g_out_len + len);
	if (!p)
		return -1;
	g_out = p;
	memcpy(g_out + g_out_len, buf, len);
	g_out_len += len;
	return 0;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static float lef(const uint8_t *p)
{
	uint32_t v = le32(p);
	float f;
	memcpy(&f, &v, 4);
	return f;
}

TEST nmea_rmc_gga(void)
{
	rtd_fix_t f = {0};
	ASSERT_EQ(RTD_NMEA_GGA,
		  rtd_nmea_parse(
			  "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47", &f));
	ASSERT_EQ(
		RTD_NMEA_RMC,
		rtd_nmea_parse("$GNRMC,170000.000,A,3403.1320,N,11814.6220,W,10.00,45.0,181126,,,A*"
			       "56\r\n",
			       &f));
	ASSERT(f.valid);
	ASSERT(fabs(f.lat - (34 + 3.132 / 60)) < 1e-9);
	ASSERT(fabs(f.lon + (118 + 14.622 / 60)) < 1e-9);
	ASSERT_EQ(8, f.sats);
	ASSERT_EQ(2026, f.year);
	ASSERT_EQ(1795021200000000LL, rtd_fix_utc_us(&f));
	PASS();
}

TEST nmea_rejects(void)
{
	rtd_fix_t f = {0};
	/* bad checksum, missing checksum, no fix */
	ASSERT_EQ(RTD_NMEA_BAD,
		  rtd_nmea_parse(
			  "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*48", &f));
	ASSERT_EQ(RTD_NMEA_BAD, rtd_nmea_parse("$GPRMC,003543.840,V,,,,,0.00,,060180,,,N", &f));
	ASSERT_EQ(RTD_NMEA_RMC, rtd_nmea_parse("$GPRMC,003543.840,V,,,,,0.00,,060180,,,N*51", &f));
	ASSERT_FALSE(f.valid);
	/* the receiver's 1980 power-on date is not a time */
	ASSERT_EQ(0, rtd_fix_utc_us(&f));
	PASS();
}

/* Wrap a sentence body in $...*hh and feed it at now_us */
static int feed(rtd_fix_t *f, const char *body, int64_t now_us)
{
	char line[160];
	unsigned sum = 0;
	for (const char *p = body; *p; p++)
		sum ^= (unsigned char)*p;
	snprintf(line, sizeof(line), "$%s*%02X\r\n", body, sum);
	return rtd_nmea_parse_at(line, f, now_us);
}

#define S 1000000LL

static const rtd_sat_t *find(const rtd_sat_t *sky, int n, int sys, int prn)
{
	for (int i = 0; i < n; i++)
		if (sky[i].sys == sys && sky[i].prn == prn)
			return &sky[i];
	return NULL;
}

TEST gsv_multi_sentence_set(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	memset(&f, 0, sizeof(f));
	ASSERT_EQ(-1, rtd_sky_get(&f, 0, sky, RTD_SKY_MAX)); /* no GSV ever: no sky */

	ASSERT_EQ(RTD_NMEA_GSV,
		  feed(&f, "GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00", S));
	ASSERT_EQ(RTD_NMEA_GSV,
		  feed(&f, "GPGSV,3,2,11,14,25,170,00,16,57,208,39,18,67,296,40,19,40,246,00", S));
	ASSERTm("set not complete: nothing published", rtd_sky_get(&f, S, sky, RTD_SKY_MAX) == 0);
	ASSERT_EQ(RTD_NMEA_GSV,
		  feed(&f, "GPGSV,3,3,11,22,42,067,42,24,14,311,43,27,05,244,00,,,,", S));
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(11, n);
	ASSERT_EQ(RTD_SYS_GPS, sky[0].sys);
	ASSERT_EQ(3, sky[0].prn);
	ASSERT_EQ(3, sky[0].el);
	ASSERT_EQ(111, sky[0].az);
	ASSERT_EQ(0, sky[0].snr);
	const rtd_sat_t *s = find(sky, n, RTD_SYS_GPS, 18);
	ASSERT(s);
	ASSERT_EQ(67, s->el);
	ASSERT_EQ(296, s->az);
	ASSERT_EQ(40, s->snr);
	for (int i = 1; i < n; i++)
		ASSERT(sky[i - 1].prn < sky[i].prn);
	ASSERT_STR_EQ("GPS", rtd_sys_name(sky[0].sys));
	PASS();
}

TEST gsv_new_set_replaces_old(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,2,1,05,01,10,010,30,02,20,020,31,03,30,030,32,04,40,040,33", S);
	feed(&f, "GPGSV,2,2,05,05,50,050,34", S);
	ASSERT_EQ(5, rtd_sky_get(&f, S, sky, RTD_SKY_MAX));
	feed(&f, "GPGSV,1,1,02,09,10,010,20,10,20,020,21", 2 * S);
	int n = rtd_sky_get(&f, 2 * S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2, n);
	ASSERT_EQ(9, sky[0].prn);
	ASSERT_EQ(10, sky[1].prn);

	/* a set that loses its second sentence leaves the old list in place */
	feed(&f, "GPGSV,3,1,09,20,10,010,20,21,20,020,21,22,10,010,20,23,20,020,21", 3 * S);
	feed(&f, "GPGSV,3,3,09,28,10,010,20", 3 * S);
	n = rtd_sky_get(&f, 3 * S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2, n);
	ASSERT_EQ(9, sky[0].prn);
	/* and one that starts mid-set is ignored */
	feed(&f, "GPGSV,2,2,05,05,50,050,34", 3 * S);
	ASSERT_EQ(2, rtd_sky_get(&f, 3 * S, sky, RTD_SKY_MAX));
	PASS();
}

TEST gsv_mixed_talkers(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	memset(&f, 0, sizeof(f));
	feed(&f, "GLGSV,1,1,02,65,30,100,35,81,12,200,28", S);
	feed(&f, "GAGSV,1,1,01,05,45,090,41", S);
	feed(&f, "GBGSV,1,1,01,03,60,150,38", S);
	feed(&f, "BDGSV,1,1,01,03,61,151,37", S); /* old BeiDou talker: same system */
	feed(&f, "GQGSV,1,1,01,02,70,010,33", S);
	feed(&f, "GPGSV,1,1,02,07,20,030,44,02,80,300,30", S);
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(7, n); /* BeiDou 3 on two talkers counts once */
	/* GPS, GLONASS, Galileo, BeiDou, QZSS; PRN order inside each */
	ASSERT_EQ(RTD_SYS_GPS, sky[0].sys);
	ASSERT_EQ(2, sky[0].prn);
	ASSERT_EQ(7, sky[1].prn);
	ASSERT_EQ(RTD_SYS_GLONASS, sky[2].sys);
	ASSERT_EQ(65, sky[2].prn);
	ASSERT_EQ(RTD_SYS_GLONASS, sky[3].sys);
	ASSERT_EQ(RTD_SYS_GALILEO, sky[4].sys);
	ASSERT_EQ(RTD_SYS_BEIDOU, sky[5].sys);
	ASSERT_EQ(38, sky[5].snr);
	ASSERT_EQ(RTD_SYS_QZSS, sky[6].sys);
	ASSERT_STR_EQ("Galileo", rtd_sys_name(sky[4].sys));
	ASSERT_STR_EQ("BeiDou", rtd_sys_name(sky[5].sys));
	ASSERT_STR_EQ("?", rtd_sys_name(RTD_SYS_UNKNOWN));
	feed(&f, "GNGSV,1,1,01,10,30,100,20", S);
	n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(RTD_SYS_UNKNOWN, sky[n - 1].sys);
	PASS();
}

TEST gsv_empty_fields(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	memset(&f, 0, sizeof(f));
	/* not tracked: no SNR; not yet located: no elevation or azimuth */
	feed(&f, "GPGSV,1,1,04,05,,,,06,40,100,,07,,,25,08,30,200,31", S);
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(4, n); /* 05 has nothing but its number: still a satellite */
	ASSERT_EQ(5, sky[0].prn);
	ASSERT_EQ(RTD_SKY_NA, sky[0].el);
	ASSERT_EQ(RTD_SKY_NA, sky[0].snr);
	ASSERT_EQ(40, sky[1].el);
	ASSERT_EQ(RTD_SKY_NA, sky[1].snr);
	ASSERT_EQ(RTD_SKY_NA, sky[2].el);
	ASSERT_EQ(25, sky[2].snr);
	/* nothing in view is a valid, empty set */
	feed(&f, "GPGSV,1,1,00", 2 * S);
	ASSERT_EQ(0, rtd_sky_get(&f, 2 * S, sky, RTD_SKY_MAX));
	PASS();
}

TEST gsv_signal_id(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	memset(&f, 0, sizeof(f));
	/* NMEA 4.10: one set per signal, a trailing signal id; PRN 5 on L1 and L5 */
	feed(&f, "GPGSV,1,1,02,05,50,100,30,07,20,200,25,1", S);
	feed(&f, "GPGSV,1,1,01,05,50,100,41,8", S);
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2, n);
	ASSERT_EQ(5, sky[0].prn);
	ASSERTm("the stronger signal wins", 41 == sky[0].snr);
	ASSERT_EQ(25, sky[1].snr);
	/* a short last sentence with a signal id (one satellite) and an empty id */
	feed(&f, "GAGSV,2,1,05,01,10,010,20,02,20,020,21,03,30,030,22,04,40,040,23,7", S);
	feed(&f, "GAGSV,2,2,05,05,50,050,24,7", S);
	feed(&f, "GAGSV,1,1,01,09,50,050,26,", S);
	n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2 + 5 + 1, n);
	PASS();
}

TEST gsa_marks_used(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	double pd = 0, hd = 0, vd = 0;
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,1,1,04,02,10,010,30,05,20,020,31,07,30,030,32,09,40,040,33", S);
	feed(&f, "GLGSV,1,1,02,65,10,010,30,66,20,020,31", S);
	ASSERT_EQ(0, rtd_sky_dops(&f, S, &pd, &hd, &vd));
	/* old style: talker GP lists the GPS ones, GL the GLONASS ones */
	ASSERT_EQ(RTD_NMEA_GSA, feed(&f, "GPGSA,A,3,02,07,,,,,,,,,,,2.1,1.2,1.7", S));
	feed(&f, "GLGSA,A,3,66,,,,,,,,,,,,2.1,1.2,1.7", S);
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(6, n);
	ASSERT(sky[0].used && !sky[1].used && sky[2].used && !sky[3].used);
	ASSERT(!find(sky, n, RTD_SYS_GLONASS, 65)->used);
	ASSERT(find(sky, n, RTD_SYS_GLONASS, 66)->used);
	ASSERT_EQ(3, rtd_sky_dops(&f, S, &pd, &hd, &vd));
	ASSERT(fabs(pd - 2.1) < 1e-9 && fabs(hd - 1.2) < 1e-9 && fabs(vd - 1.7) < 1e-9);

	/* 4.10: GN with a system id; PRN 5 is used on GPS only, not on a BeiDou 5 */
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,1,1,01,05,10,010,30", S);
	feed(&f, "GBGSV,1,1,01,05,10,010,30", S);
	feed(&f, "GNGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2,1", S);
	n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2, n);
	ASSERT(sky[0].used);
	ASSERT_EQ(RTD_SYS_BEIDOU, sky[1].sys);
	ASSERT(!sky[1].used);
	feed(&f, "GNGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2,4", S);
	ASSERT(rtd_sky_get(&f, S, sky, RTD_SKY_MAX) == 2 && sky[1].used);

	/* GN without ids: one sentence per system in a burst, all kept; the next burst replaces */
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,1,1,02,02,10,010,30,03,10,010,30", S);
	feed(&f, "GLGSV,1,1,01,65,10,010,30", S);
	feed(&f, "GNGSA,A,3,02,,,,,,,,,,,,1.5,0.9,1.2", S);
	feed(&f, "GNGSA,A,3,65,,,,,,,,,,,,1.5,0.9,1.2", S);
	n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT(n == 3 && sky[0].used && !sky[1].used && sky[2].used);
	feed(&f, "GPGSV,1,1,02,02,10,010,30,03,10,010,30", 2 * S);
	feed(&f, "GLGSV,1,1,01,65,10,010,30", 2 * S);
	feed(&f, "GNGSA,A,3,03,,,,,,,,,,,,1.5,0.9,1.2", 2 * S);
	n = rtd_sky_get(&f, 2 * S, sky, RTD_SKY_MAX);
	ASSERT(n == 3 && !sky[0].used && sky[1].used && !sky[2].used);

	/* no fix: nobody is used */
	feed(&f, "GNGSA,A,1,,,,,,,,,,,,,,,", 3 * S);
	feed(&f, "GPGSV,1,1,02,02,10,010,30,03,10,010,30", 3 * S);
	n = rtd_sky_get(&f, 3 * S, sky, RTD_SKY_MAX);
	/* the GLONASS set from 2 * S is still fresh: three in view, none used */
	ASSERT(n == 3 && !sky[0].used && !sky[1].used && !sky[2].used);
	ASSERT_EQ(1, rtd_sky_dops(&f, 3 * S, &pd, &hd, &vd));
	PASS();
}

TEST sky_goes_stale(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX];
	double pd, hd, vd;
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,1,1,01,02,10,010,30", 10 * S);
	feed(&f, "GLGSV,1,1,01,65,10,010,30", 12 * S);
	feed(&f, "GPGSA,A,3,02,,,,,,,,,,,,1.5,0.9,1.2", 10 * S);
	ASSERT_EQ(2, rtd_sky_get(&f, 14 * S, sky, RTD_SKY_MAX));
	ASSERT(sky[0].used);
	/* GPS last heard at 10 s: gone after 5 s; GLONASS (12 s) lives on */
	ASSERT_EQ(2, rtd_sky_get(&f, 15 * S, sky, RTD_SKY_MAX));
	ASSERT_EQ(1, rtd_sky_get(&f, 15 * S + 1, sky, RTD_SKY_MAX));
	ASSERT_EQ(RTD_SYS_GLONASS, sky[0].sys);
	ASSERT_EQ(0, rtd_sky_get(&f, 17 * S + 1, sky, RTD_SKY_MAX));
	ASSERTm("an empty sky is not the same as no GSV ever",
		rtd_sky_get(&f, 99 * S, sky, 4) == 0);
	ASSERT_EQ(0, rtd_sky_dops(&f, 15 * S + 1, &pd, &hd, &vd));
	/* a refresh brings it back, without the stale GSA's used flag */
	feed(&f, "GPGSV,1,1,01,02,10,010,30", 20 * S);
	ASSERT(rtd_sky_get(&f, 20 * S, sky, RTD_SKY_MAX) == 1 && !sky[0].used);
	PASS();
}

TEST sky_is_bounded_and_survives_garbage(void)
{
	static rtd_fix_t f;
	rtd_sat_t sky[RTD_SKY_MAX + 8];
	char body[160];
	memset(&f, 0, sizeof(f));

	/* nine sentences of four for one talker: capped at a slot's size */
	for (int m = 1; m <= 9; m++) {
		snprintf(body, sizeof(body),
			 "GPGSV,9,%d,36,%d,10,010,30,%d,10,010,30,%d,10,010,30,%d,10,010,30", m,
			 m * 4 - 3, m * 4 - 2, m * 4 - 1, m * 4);
		feed(&f, body, S);
	}
	int n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX + 8);
	ASSERT_EQ(RTD_SKY_SLOT_SATS, n);

	/* every talker and signal id at once: never past 64, never past max */
	static const char *const talkers[] = {"GP", "GL", "GA", "GB", "GQ", "GN"};
	for (int t = 0; t < 6; t++)
		for (int sig = 0; sig < 4; sig++)
			for (int m = 1; m <= 6; m++) {
				snprintf(body, sizeof(body),
					 "%sGSV,6,%d,24,%d,10,010,30,%d,10,010,30,%d,10,010,30,%d,"
					 "10,010,30,%d",
					 talkers[t], m, m * 4 - 3 + sig, m * 4 - 2, m * 4 - 1,
					 m * 4, sig);
				feed(&f, body, 2 * S);
			}
	n = rtd_sky_get(&f, 2 * S, sky, RTD_SKY_MAX + 8);
	ASSERT(n > 0 && n <= RTD_SKY_MAX);
	ASSERT_EQ(5, rtd_sky_get(&f, 2 * S, sky, 5));

	/* garbage: out of range values, empty numbers, short and over-long sentences */
	memset(&f, 0, sizeof(f));
	feed(&f, "GPGSV,1,1,04,300,10,010,30,0,10,010,30,xx,10,010,30,-5,10,010,30", S);
	feed(&f, "GPGSV,0,0,04,02,10,010,30", S);
	feed(&f, "GPGSV,2,3,04,02,10,010,30", S);
	feed(&f, "GPGSV,a,b,c", S);
	feed(&f, "GPGSV,1", S);
	feed(&f, "GPGSV", S);
	feed(&f, "GPGSA,A,3,02", S);
	feed(&f, "GPGSA,A,3,99999,-1,x,,,,,,,,,,1,1,1,9", S);
	ASSERT_EQ(0, rtd_sky_get(&f, S, sky, RTD_SKY_MAX));
	feed(&f, "GPGSV,1,1,02,02,95,400,100,03,-91,361,-3", S);
	n = rtd_sky_get(&f, S, sky, RTD_SKY_MAX);
	ASSERT_EQ(2, n);
	ASSERT_EQ(RTD_SKY_NA, sky[0].el);
	ASSERT_EQ(RTD_SKY_NA, sky[0].az);
	ASSERT_EQ(RTD_SKY_NA, sky[0].snr);
	ASSERT_EQ(RTD_SKY_NA, sky[1].el);
	ASSERT_EQ(RTD_SKY_NA, sky[1].snr);
	/* a bad checksum changes nothing */
	ASSERT_EQ(RTD_NMEA_BAD, rtd_nmea_parse_at("$GPGSV,1,1,01,09,10,010,30*00", &f, S));
	ASSERT_EQ(2, rtd_sky_get(&f, S, sky, RTD_SKY_MAX));
	/* RMC/GGA are unaffected by any of this */
	ASSERT_EQ(RTD_NMEA_GGA,
		  feed(&f, "GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,", S));
	ASSERT_EQ(8, f.sats);
	PASS();
}

TEST gps_box_layout(void)
{
	rtd_record_t r = {
		.flags = RTD_F_GPS | RTD_F_FIX | RTD_F_TIME | RTD_F_ACCEL,
		.utc_us = 1795021200000000LL + 5000000, /* 2026-11-18 17:00:05 */
		.lat = 34.0522,
		.lon = -118.2437,
		.speed_kn = 30.0f,
		.course_deg = 90.0f,
		.acc_g = {0.5f, -0.25f, 1.0f},
	};
	uint8_t b[RMR_GPS_BOX_SIZE];
	rmr_gps_build(b, &r);
	ASSERT_EQ(RMR_GPS_BOX_SIZE, be32(b));
	ASSERT_MEM_EQ("freeGPS ", b + 4, 8);
	ASSERT_EQ(17u, le32(b + 0x10));
	ASSERT_EQ(5u, le32(b + 0x18));
	ASSERT_EQ(26u, le32(b + 0x1c));
	ASSERT_EQ(11u, le32(b + 0x20));
	ASSERT_MEM_EQ("ANW", b + 0x28, 3);
	ASSERT(fabsf(lef(b + 0x2c) - 3403.132f) < 0.01f);
	ASSERT(fabsf(lef(b + 0x30) - 11814.622f) < 0.01f);
	ASSERT_EQ(128u, le32(b + 0x3c));
	ASSERT_EQ((uint32_t)-64, le32(b + 0x40));
	ASSERT_MEM_EQ("RTDx", b + 0x80, 4);
	PASS();
}

TEST gps_index_after_mvhd(void)
{
	g_out_len = 0;
	rmr_mux_t *m = rmr_mux_create(out_write, NULL);
	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_L16, .sample_rate = 16000, .channels = 1, .bits_per_sample = 16};
	rmr_mux_set_audio(m, &ap);
	ASSERT_EQ(0, rmr_mux_enable_gps(m, 4));
	ASSERT_EQ(0, rmr_mux_start(m));

	/* moov's first child is mvhd, the second the reserved index */
	uint32_t moov = be32(g_out);
	ASSERT_MEM_EQ("moov", g_out + moov + 4, 4);
	uint32_t mvhd = moov + 8;
	uint32_t gps = mvhd + be32(g_out + mvhd);
	ASSERT_MEM_EQ("gps ", g_out + gps + 4, 4);
	ASSERT_EQ(16u + 8 * 4, be32(g_out + gps));

	for (uint32_t i = 0; i < 6; i++) /* two past capacity are dropped */
		rmr_mux_gps_add(m, 1000 + i * 256);
	uint8_t *idx;
	uint32_t len;
	uint64_t off;
	ASSERT_EQ(0, rmr_mux_gps_index(m, RMR_GPS_BOX_SIZE, &idx, &len, &off));
	ASSERT_EQ((uint64_t)gps + 8, off);
	ASSERT_EQ(8u + 8 * 4, len);
	ASSERT_EQ(0x101u, be32(idx));
	ASSERT_EQ(4u, be32(idx + 4));
	ASSERT_EQ(1000u + 3 * 256, be32(idx + 8 + 8 * 3));
	ASSERT_EQ(256u, be32(idx + 12 + 8 * 3));
	free(idx);
	rmr_mux_destroy(m);
	free(g_out);
	g_out = NULL;
	PASS();
}

SUITE(gps_suite)
{
	RUN_TEST(nmea_rmc_gga);
	RUN_TEST(nmea_rejects);
	RUN_TEST(gsv_multi_sentence_set);
	RUN_TEST(gsv_new_set_replaces_old);
	RUN_TEST(gsv_mixed_talkers);
	RUN_TEST(gsv_empty_fields);
	RUN_TEST(gsv_signal_id);
	RUN_TEST(gsa_marks_used);
	RUN_TEST(sky_goes_stale);
	RUN_TEST(sky_is_bounded_and_survives_garbage);
	RUN_TEST(gps_box_layout);
	RUN_TEST(gps_index_after_mvhd);
}
