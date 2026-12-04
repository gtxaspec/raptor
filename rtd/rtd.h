/*
 * rtd.h -- RTD (Raptor Telematics Daemon) records
 *
 * rtd publishes one record per GPS epoch (1 Hz, or once a second on
 * its own clock while the receiver is silent) on the "telematics" ring.
 * rmr embeds the records in recordings; anything else may read them.
 */

#ifndef RTD_H
#define RTD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTD_RING	"telematics"
#define RTD_REC_VERSION 1

#define RTD_F_GPS	0x01 /* receiver talking */
#define RTD_F_FIX	0x02 /* position valid */
#define RTD_F_TIME	0x04 /* utc_us valid */
#define RTD_F_ACCEL	0x08 /* acc_* valid */
#define RTD_F_IMPACT	0x10 /* impact threshold crossed this epoch */

typedef struct {
	uint16_t version;
	uint16_t flags;
	uint8_t sats;
	uint8_t quality; /* GGA fix quality */
	uint16_t reserved;
	int64_t ts_us;	/* rss_timestamp_us() of the epoch */
	int64_t utc_us; /* receiver UTC */
	double lat;	/* degrees, + = north */
	double lon;	/* degrees, + = east */
	float alt_m;
	float speed_kn;
	float course_deg;
	float hdop;
	float acc_g[3];	 /* the sample furthest from rest this epoch */
	float acc_dev_g; /* its distance from the resting vector */
} rtd_record_t;

/* ── NMEA ── */

#define RTD_NMEA_BAD   -1
#define RTD_NMEA_OTHER 0
#define RTD_NMEA_RMC   1
#define RTD_NMEA_GGA   2
#define RTD_NMEA_GSV   3
#define RTD_NMEA_GSA   4

/* ── Satellites in view (GSV) and used in the fix (GSA) ── */

#define RTD_SKY_MAX	   64	     /* satellites reported, all systems together */
#define RTD_SKY_STALE_US   5000000   /* a set not refreshed for this long is dropped */
#define RTD_SKY_NA	   INT16_MIN /* elevation, azimuth or SNR not reported */
#define RTD_SKY_SLOTS	   12	     /* (talker, signal id) GSV sets tracked at once */
#define RTD_SKY_SLOT_SATS  24	     /* GSV allows 6 sentences of 4 */
#define RTD_SKY_USED_SLOTS 8
#define RTD_SKY_USED_MAX   36

enum {
	RTD_SYS_GPS,
	RTD_SYS_GLONASS,
	RTD_SYS_GALILEO,
	RTD_SYS_BEIDOU,
	RTD_SYS_QZSS,
	RTD_SYS_UNKNOWN,
};

typedef struct {
	uint8_t sys; /* RTD_SYS_* */
	uint8_t prn;
	bool used;	     /* in the fix (GSA) */
	int16_t el, az, snr; /* degrees, degrees, dB-Hz; RTD_SKY_NA when absent */
} rtd_sat_t;

typedef struct {
	uint8_t sys; /* RTD_SYS_UNKNOWN matches any system (GN GSA without a system id) */
	uint8_t prn;
} rtd_used_t;

typedef struct {
	char talker[2];
	uint8_t sig; /* NMEA 4.10 signal id, 0 when the sentence has none */
	bool live;
	uint8_t n, pend_n, pend_next; /* pend_next 0 = no set being assembled */
	int64_t updated_us, touched_us;
	rtd_sat_t sat[RTD_SKY_SLOT_SATS];
	rtd_sat_t pend[RTD_SKY_SLOT_SATS];
} rtd_sky_slot_t;

typedef struct {
	char talker[2];
	uint8_t sysid; /* NMEA 4.10 GSA system id, 0 when absent */
	bool live;
	uint8_t n;
	int64_t updated_us;
	rtd_used_t used[RTD_SKY_USED_MAX];
} rtd_used_slot_t;

typedef struct {
	bool seen_gsv; /* the receiver sends GSV at all */
	rtd_sky_slot_t gsv[RTD_SKY_SLOTS];
	rtd_used_slot_t gsa[RTD_SKY_USED_SLOTS];
	int gsa_fix; /* 1 none, 2 2D, 3 3D; 0 = no GSA yet */
	double pdop, hdop, vdop;
	int64_t gsa_us;
} rtd_sky_t;

typedef struct {
	bool valid; /* RMC status A */
	bool have_time;
	bool have_date;
	int year, mon, day, hour, min;
	double sec;
	double lat, lon;
	double speed_kn, course_deg;
	int quality, sats;
	double hdop, alt_m;
	rtd_sky_t sky;
} rtd_fix_t;

/* Parse one sentence (with or without the CR/LF) into fix. Fields a
 * sentence does not carry are left alone, so RMC and GGA accumulate.
 * now_us stamps GSV/GSA sets for the staleness check; any monotonic clock. */
int rtd_nmea_parse_at(const char *line, rtd_fix_t *fix, int64_t now_us);
int rtd_nmea_parse(const char *line, rtd_fix_t *fix);

/* The satellites in view at now_us: every live set merged (a satellite on two
 * signals once, with the better SNR), used flags from GSA, sorted by system
 * then PRN. Returns the count, at most max; -1 until a GSV has ever been seen. */
int rtd_sky_get(const rtd_fix_t *fix, int64_t now_us, rtd_sat_t *out, int max);
const char *rtd_sys_name(int sys);
/* The latest GSA's dilutions while fresh; returns its fix type (1 none, 2 2D,
 * 3 3D) or 0 when there is none. */
int rtd_sky_dops(const rtd_fix_t *fix, int64_t now_us, double *pdop, double *hdop, double *vdop);

/* UTC microseconds from the fix's date and time, or 0 without both. */
int64_t rtd_fix_utc_us(const rtd_fix_t *fix);

/* ── Accelerometer ── */

typedef struct {
	int fd;
	int addr;
	float scale; /* g per LSB of the left-justified 16-bit sample */
} rtd_accel_t;

int rtd_accel_open(rtd_accel_t *a, int bus, int addr);
int rtd_accel_read(rtd_accel_t *a, float g[3]);
void rtd_accel_close(rtd_accel_t *a);

/* ── Simulated drive ([telematics] sim = true) ── */

#define RTD_SIM_IMPACT_SAMPLES 4 /* 80 ms at 50 Hz: the filter wants two in a row */

typedef struct {
	uint32_t seed;
	double lat, lon;     /* where the drive starts */
	int fix_after_s;     /* cold start: no fix before this */
	int dropout_every_s; /* fix lost for a few seconds once per period, 0 = never */
	int impact_every_s;  /* 0 = no impacts */
	float impact_g;	     /* size of a simulated impact */
} rtd_sim_cfg_t;

typedef struct {
	rtd_sim_cfg_t cfg;
	uint32_t rng;
	int64_t start_us, last_us;
	double lat, lon, alt_m, heading, speed_mps;
	float rest[3];
	int64_t next_impact_us; /* 0 = no impacts */
	int impact_left;	/* samples left in the current impact */
	int impacts;		/* started so far */
} rtd_sim_t;

void rtd_sim_init(rtd_sim_t *s, const rtd_sim_cfg_t *cfg, int64_t now_us);
/* One epoch of NMEA (GGA then RMC, CRLF-terminated) into buf; returns its
 * length. now_us drives the drive, utc_us is the time the receiver reports. */
int rtd_sim_nmea(rtd_sim_t *s, int64_t now_us, int64_t utc_us, char *buf, size_t len);
bool rtd_sim_has_fix(const rtd_sim_t *s, int64_t now_us);
/* One g-sensor sample, at the configured rate */
void rtd_sim_accel(rtd_sim_t *s, int64_t now_us, float g[3]);

#endif /* RTD_H */
