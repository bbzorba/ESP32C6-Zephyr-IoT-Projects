/*
 * The last 24 h of BME688 and SCD40 readings as 5-minute averages, for the retained
 * MQTT topic <prefix>/history that fills the live page's charts (the page
 * itself only keeps what a browser saw while it was open):
 *
 *   {"step":300,"end":<unix s>,"temp_c":[..],"humidity":[..],"pressure_hpa":[..],
 *    "co2_ppm":[..],"lux":[..],"soil1":[..],..,"soil6":[..]}
 *
 * plus the Drone/Rover node (i.MX) as one character per bucket, oldest first:
 *
 *   "m7":"111100--..."      M7 (ArduPilot) 1 = responded the whole bucket,
 *                           0 = not responding at least once, - = no report
 *   "health":"1100----..."  ArduPilot sensor health 1 = healthy, 0 = unhealthy
 *                           at least once, - = N/A (M7 silent or no report)
 *
 * oldest value first, the last one for the bucket starting at "end", null
 * where there is no reading. soilN (living-room soil moisture %, sensor SN)
 * is left out when it has no reading in the 24 h, and so are the last soil
 * series if the message would not fit the MQTT buffer. Buckets are aligned to Unix time, so nothing is
 * stored before the clock is synced (wallclock.c).
 *
 * The data lives in RAM. After a restart mqtt_pub.c reads the retained
 * message back once and history_restore() fills the gaps, so a reboot or an
 * update doesn't wipe the charts.
 *
 * Writer: history_add() on the sampler tick (main). Readers/merger: the MQTT
 * thread. All under one mutex.
 */

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "app.h"

LOG_MODULE_REGISTER(history, LOG_LEVEL_INF);

#define STEP_S  300                     /* 5 minutes */
#define SLOTS   (24 * 3600 / STEP_S)    /* 288 */
#define NONE    INT16_MIN

enum { TEMP, HUM, PRES, CO2, LUX, SOIL1, NSERIES = SOIL1 + 6 };

static const struct {
	const char *key;
	int scale;      /* stored as value * scale in an int16 */
	int decimals;
} series[NSERIES] = {
	[TEMP] = { "temp_c", 100, 2 },
	[HUM]  = { "humidity", 10, 1 },
	[PRES] = { "pressure_hpa", 10, 1 },
	[CO2]  = { "co2_ppm", 1, 0 },
	[LUX]  = { "lux", 1, 0 },          /* clamped to 32767 lx */
	[SOIL1 + 0] = { "soil1", 1, 0 },   /* percent 0..100 */
	[SOIL1 + 1] = { "soil2", 1, 0 },
	[SOIL1 + 2] = { "soil3", 1, 0 },
	[SOIL1 + 3] = { "soil4", 1, 0 },
	[SOIL1 + 4] = { "soil5", 1, 0 },
	[SOIL1 + 5] = { "soil6", 1, 0 },
};

/* 11 x 288 x 2 B = 6.3 KB in the otherwise unused 16 KB LP RAM: main RAM is
 * full. NOLOAD/no-init: advance_to() fills every slot with NONE on first use. */
static int16_t slot[NSERIES][SLOTS] __attribute__((section(".rtc_noinit.history")));

/* Drone/Rover node states, '1' / '0' / '-' per bucket (2 x 288 B, LP RAM too) */
enum { ST_M7, ST_HEALTH, NSTATES };
static const char *const state_key[NSTATES] = { "m7", "health" };
static char st_slot[NSTATES][SLOTS] __attribute__((section(".rtc_noinit.history")));
static uint8_t st_seen[NSTATES];        /* bucket being built: BIT(0) ok seen, BIT(1) bad seen */
static uint32_t end_b;          /* bucket (Unix s / STEP_S) of the newest slot, 0 = none */
static uint32_t cur_b;          /* bucket being averaged, 0 = none */
static double sum[NSERIES];
/* Samples per series: the BME688 and the SCD40 can be present independently */
static uint32_t count[NSERIES];
static bool dirty;
static K_MUTEX_DEFINE(lock);

static int16_t *at(int s, uint32_t b)
{
	return &slot[s][b % SLOTS];
}

/* Moves the window so that b is the newest bucket; skipped buckets become null */
static void advance_to(uint32_t b)
{
	if (end_b == 0) {
		for (int s = 0; s < NSERIES; s++) {
			for (int i = 0; i < SLOTS; i++) {
				slot[s][i] = NONE;
			}
		}
		memset(st_slot, '-', sizeof(st_slot));
		end_b = b;
		return;
	}
	for (uint32_t x = end_b + 1, n = 0; x <= b && n < SLOTS; x++, n++) {
		for (int s = 0; s < NSERIES; s++) {
			*at(s, x) = NONE;
		}
		for (int s = 0; s < NSTATES; s++) {
			st_slot[s][x % SLOTS] = '-';
		}
	}
	end_b = MAX(end_b, b);
}

static void finish_bucket(void)
{
	advance_to(cur_b);
	for (int s = 0; s < NSERIES; s++) {
		double v = count[s] ? sum[s] / count[s] * series[s].scale : 0;

		*at(s, cur_b) = count[s] ? (int16_t)CLAMP(lround(v), INT16_MIN + 1, INT16_MAX) : NONE;
		sum[s] = 0;
		count[s] = 0;
	}
	for (int s = 0; s < NSTATES; s++) {
		st_slot[s][cur_b % SLOTS] = (st_seen[s] & BIT(1)) ? '0' : (st_seen[s] & BIT(0)) ? '1' : '-';
		st_seen[s] = 0;
	}
	dirty = true;
}

void history_add(const struct readings *r)
{
	uint32_t ts = wallclock_unix(r->at);
	uint32_t b = ts / STEP_S;

	if (ts == 0) {
		return;
	}

	k_mutex_lock(&lock, K_FOREVER);
	if (cur_b != 0 && b != cur_b) {
		finish_bucket();
	}
	cur_b = b;
	if (r->env_state == 0) {
		sum[TEMP] += r->temp_c;
		sum[HUM] += r->humidity;
		sum[PRES] += r->pressure_hpa;
		count[TEMP]++;
		count[HUM]++;
		count[PRES]++;
	}
	if (r->m7_state >= 0) {
		st_seen[ST_M7] |= r->m7_state ? BIT(0) : BIT(1);
	}
	if (r->health_state >= 0) {
		st_seen[ST_HEALTH] |= r->health_state ? BIT(0) : BIT(1);
	}
	if (r->co2_state == 0) {
		sum[CO2] += r->co2_ppm;
		count[CO2]++;
	}
	if (r->lr_online) {
		if (r->lux >= 0) { /* -1 = N/A: not averaged */
			sum[LUX] += r->lux;
			count[LUX]++;
		}
		for (int i = 0; i < MIN(r->lr_moist_n, NSERIES - SOIL1); i++) {
			if (r->lr_moist[i] <= 100) {
				sum[SOIL1 + i] += r->lr_moist[i];
				count[SOIL1 + i]++;
			}
		}
	}
	k_mutex_unlock(&lock);
}

bool history_due(void)
{
	return dirty;
}

static int put_value(char *buf, size_t len, int16_t v, int decimals)
{
	int div = decimals == 2 ? 100 : 10;
	int a = abs(v);

	if (v == NONE) {
		return snprintf(buf, len, "null");
	}
	if (decimals == 0) {
		return snprintf(buf, len, "%d", v);
	}
	return snprintf(buf, len, "%s%d.%0*d", v < 0 ? "-" : "", a / div, decimals, a % div);
}

int history_encode(char *buf, size_t len)
{
	size_t n;
	int ret = -ENODATA;

	k_mutex_lock(&lock, K_FOREVER);
	if (end_b == 0) {
		goto out;
	}
	n = snprintf(buf, len, "{\"step\":%d,\"end\":%u", STEP_S, (unsigned int)(end_b * STEP_S));
	for (int s = 0; s < NSERIES && n < len; s++) {
		size_t start = n;
		bool any = s < SOIL1;

		for (int i = 0; i < SLOTS && !any; i++) {
			any = slot[s][i] != NONE;
		}
		if (s == SOIL1) {
			for (int k = 0; k < NSTATES && n + SLOTS + 16 < len; k++) {
				n += snprintf(buf + n, len - n, ",\"%s\":\"", state_key[k]);
				for (uint32_t b = end_b - SLOTS + 1, i = 0; i < SLOTS; b++, i++) {
					buf[n++] = st_slot[k][b % SLOTS];
				}
				buf[n++] = '"';
			}
			start = n;
		}
		if (!any) {
			continue; /* soil sensor without a reading in the 24 h */
		}
		n += snprintf(buf + n, len - n, ",\"%s\":[", series[s].key);
		for (uint32_t b = end_b - SLOTS + 1, i = 0; i < SLOTS && n < len; b++, i++) {
			if (i > 0) {
				buf[n++] = ',';
			}
			n += put_value(buf + n, len - n, *at(s, b), series[s].decimals);
		}
		if (n < len) {
			buf[n++] = ']';
		}
		if (s >= SOIL1 && n + 2 > len) {
			/* optional series: drop it and the rest rather than the whole message */
			LOG_WRN("history: no room for %s..soil6", series[s].key);
			n = start;
			break;
		}
	}
	if (n + 2 > len) {
		ret = -ENOMEM;
		goto out;
	}
	buf[n++] = '}';
	buf[n] = '\0';
	dirty = false;
	ret = n;
out:
	k_mutex_unlock(&lock);
	return ret;
}

/* Value of "key":<number> in json, 0 if missing */
static uint32_t json_uint(const char *json, const char *key)
{
	const char *p = strstr(json, key);

	return p ? (uint32_t)strtoul(p + strlen(key), NULL, 10) : 0;
}

void history_restore(char *json, size_t len)
{
	uint32_t step, end, filled = 0;

	json[len] = '\0';
	step = json_uint(json, "\"step\":");
	end = json_uint(json, "\"end\":") / STEP_S;
	if (step != STEP_S || end == 0) {
		LOG_WRN("Retained history ignored (step %u)", (unsigned int)step);
		return;
	}

	k_mutex_lock(&lock, K_FOREVER);
	if (end_b == 0) {
		advance_to(end);
	}
	for (int s = 0; s < NSERIES; s++) {
		char key[24];
		const char *p, *close;
		uint32_t total = 0, i = 0;

		snprintf(key, sizeof(key), "\"%s\":[", series[s].key);
		p = strstr(json, key);
		if (p == NULL) {
			continue;
		}
		p += strlen(key);
		close = strchr(p, ']');
		if (close == NULL) {
			continue;
		}
		for (const char *q = p; q < close; q++) {
			total += (*q == ',');
		}
		total += (close > p);

		while (p < close && i < total) {
			uint32_t b = end - (total - 1 - i);
			char *next;
			double v;

			if (strncmp(p, "null", 4) == 0) {
				next = (char *)p + 4;
			} else {
				v = strtod(p, &next);
				if (next == p) {
					break;
				}
				/* only empty slots inside the current 24 h window */
				if (b + SLOTS > end_b && b <= end_b && *at(s, b) == NONE) {
					*at(s, b) = (int16_t)lround(v * series[s].scale);
					filled++;
				}
			}
			p = next;
			while (p < close && (*p == ',' || *p == ' ')) {
				p++;
			}
			i++;
		}
	}
	for (int k = 0; k < NSTATES; k++) {
		char key[16];
		const char *p, *close;
		uint32_t total;

		snprintf(key, sizeof(key), "\"%s\":\"", state_key[k]);
		p = strstr(json, key);
		if (p == NULL) {
			continue;
		}
		p += strlen(key);
		close = strchr(p, '"');
		if (close == NULL) {
			continue;
		}
		total = close - p;
		for (uint32_t i = 0; i < total; i++) {
			uint32_t b = end - (total - 1 - i);
			char *c = &st_slot[k][b % SLOTS];

			if ((p[i] == '0' || p[i] == '1') && b + SLOTS > end_b && b <= end_b && *c == '-') {
				*c = p[i];
				filled++;
			}
		}
	}
	dirty = dirty || filled > 0;
	k_mutex_unlock(&lock);
	LOG_INF("Restored %u values from the retained history", (unsigned int)filled);
}
