/*
 * The last 24 h of BME688 and SCD40 readings as 5-minute averages, for the retained
 * MQTT topics <prefix>/history/<key> that fill the live page's charts (the page
 * itself only keeps what a browser saw while it was open). One message per
 * series keeps the MQTT buffer small (1.3.18+):
 *
 *   <prefix>/history/temp_c  {"step":300,"end":<unix s>,"temp_c":[..]}
 *   keys: temp_c humidity pressure_hpa co2_ppm lux soil1..soil6 gas_kohm m7 health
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
 * and gas_kohm (BME688 gas resistance) are not sent without a reading in the 24 h. Buckets are aligned to Unix time, so nothing is
 * stored before the clock is synced (wallclock.c).
 *
 * The data lives in RAM. Every finished bucket also goes to flash
 * (hist_flash.c), so what was measured while offline survives a reboot or a
 * power cut and is published after the next connect. After a restart the
 * window is filled from flash first (history_init()); then mqtt_pub.c reads
 * the retained messages back once and history_restore() fills what is still
 * empty. A value is never replaced by null.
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

#include <zephyr/storage/flash_map.h>

#include "app.h"
#include "hist_flash.h"

LOG_MODULE_REGISTER(history, LOG_LEVEL_INF);

#define STEP_S  300                     /* 5 minutes */
#define SLOTS   (24 * 3600 / STEP_S)    /* 288 */
#define NONE    INT16_MIN

enum { TEMP, HUM, PRES, CO2, LUX, SOIL1, GAS = SOIL1 + 6, NSERIES };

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
	[GAS]  = { "gas_kohm", 10, 1 },   /* clamped to 3276.7 kOhm */
};

/* 12 x 288 x 2 B = 6.9 KB in the otherwise unused 16 KB LP RAM: main RAM is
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

/* The unused LP core image partition (32 KB, not touched by MCUboot or OTA) */
static const struct flash_area *fa;

static int fa_read(uint32_t off, void *buf, uint32_t len)
{
	return flash_area_read(fa, off, buf, len);
}

static int fa_write(uint32_t off, const void *buf, uint32_t len)
{
	return flash_area_write(fa, off, buf, len);
}

static int fa_erase(uint32_t off)
{
	return flash_area_erase(fa, off, HF_SECTOR);
}

static const struct hf_ops flash_ops = {
	.size = FIXED_PARTITION_SIZE(slot0_lpcore_partition),
	.read = fa_read,
	.write = fa_write,
	.erase = fa_erase,
};
BUILD_ASSERT(HF_SERIES == NSERIES && HF_STATES == NSTATES);
BUILD_ASSERT(FIXED_PARTITION_SIZE(slot0_lpcore_partition) / HF_REC_LEN >= SLOTS + HF_SECTOR / HF_REC_LEN);

static void from_flash(const struct hf_rec *rec)
{
	if (rec->slot > end_b) {
		advance_to(rec->slot);
	}
	for (int s = 0; s < NSERIES; s++) {
		if (rec->v[s] != NONE) {
			*at(s, rec->slot) = rec->v[s];
		}
	}
	for (int s = 0; s < NSTATES; s++) {
		if (rec->st[s] == '0' || rec->st[s] == '1') {
			st_slot[s][rec->slot % SLOTS] = rec->st[s];
		}
	}
}

/* Before the network and the sampler start */
void history_init(void)
{
	int n;

	if (flash_area_open(FIXED_PARTITION_ID(slot0_lpcore_partition), &fa) != 0) {
		fa = NULL;
		LOG_ERR("No flash for the history");
		return;
	}
	k_mutex_lock(&lock, K_FOREVER);
	n = hf_init(&flash_ops);
	hf_load(SLOTS, from_flash);
	dirty = n > 0;
	k_mutex_unlock(&lock);
	LOG_INF("History: %d records in flash", n);
}

static void to_flash(uint32_t b)
{
	struct hf_rec rec = { .slot = b };
	bool any = false;

	for (int s = 0; s < NSERIES; s++) {
		rec.v[s] = *at(s, b);
		any = any || rec.v[s] != NONE;
	}
	for (int s = 0; s < NSTATES; s++) {
		rec.st[s] = st_slot[s][b % SLOTS];
		any = any || rec.st[s] != '-';
	}
	if (fa != NULL && any) {
		int ret = hf_store(&rec);

		if (ret) {
			LOG_ERR("History not stored (%d)", ret);
		}
	}
}

/* The bucket may already have values from before a restart (history_flush()):
 * they stay unless the samples since then cover at least half of it. The first
 * ones after a restart are few and the sensors have just started.
 */
static void finish_bucket(void)
{
	advance_to(cur_b);
	for (int s = 0; s < NSERIES; s++) {
		double v = count[s] ? sum[s] / count[s] * series[s].scale : 0;

		if (count[s] && (*at(s, cur_b) == NONE || count[s] >= STEP_S / SAMPLE_PERIOD_S / 2)) {
			*at(s, cur_b) = (int16_t)CLAMP(lround(v), INT16_MIN + 1, INT16_MAX);
		}
		sum[s] = 0;
		count[s] = 0;
	}
	for (int s = 0; s < NSTATES; s++) {
		char *st = &st_slot[s][cur_b % SLOTS];

		if (st_seen[s] & BIT(1)) {
			*st = '0';
		} else if ((st_seen[s] & BIT(0)) && *st != '0') {
			*st = '1';
		}
		st_seen[s] = 0;
	}
	to_flash(cur_b);
	dirty = true;
}

/* Stores the unfinished bucket, before a reboot */
void history_flush(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (cur_b != 0) {
		finish_bucket();
		cur_b = 0;
	}
	k_mutex_unlock(&lock);
}

void history_add(const struct readings *r)
{
	uint32_t ts = wallclock_unix(r->at);
	uint32_t b = ts / STEP_S;

	if (ts == 0) {
		return;
	}

	k_mutex_lock(&lock, K_FOREVER);
	if (b < cur_b && cur_b - b <= 2) {
		k_mutex_unlock(&lock);
		return; /* small clock correction: keep the finished average */
	}
	if (b < cur_b) {
		/* the clock was far ahead: what is being averaged has a wrong time */
		memset(sum, 0, sizeof(sum));
		memset(count, 0, sizeof(count));
		memset(st_seen, 0, sizeof(st_seen));
	} else if (cur_b != 0 && b != cur_b) {
		finish_bucket();
	}
	if (end_b > b) {
		/* the same for finished buckets: take the window back to now */
		uint32_t wrong = MIN(end_b - b, SLOTS);

		end_b = MAX(end_b - wrong, b);
		for (uint32_t i = 1; i <= wrong; i++) {
			for (int s = 0; s < NSERIES; s++) {
				*at(s, end_b + i) = NONE;
			}
			for (int s = 0; s < NSTATES; s++) {
				st_slot[s][(end_b + i) % SLOTS] = '-';
			}
		}
		end_b = b;
	}
	cur_b = b;
	if (r->env_state == 0) {
		sum[TEMP] += r->temp_c;
		sum[HUM] += r->humidity;
		sum[PRES] += r->pressure_hpa;
		count[TEMP]++;
		count[HUM]++;
		count[PRES]++;
		if (r->gas_ohm != 0) {
			sum[GAS] += r->gas_ohm / 1000.0;
			count[GAS]++;
		}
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
		for (int i = 0; i < MIN(r->lr_moist_n, GAS - SOIL1); i++) {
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

int history_parts(void)
{
	return NSERIES + NSTATES;
}

const char *history_part_key(int part)
{
	return part < NSERIES ? series[part].key : state_key[part - NSERIES];
}

int history_encode_part(int part, char *buf, size_t len)
{
	size_t n;
	int ret = -ENODATA;

	k_mutex_lock(&lock, K_FOREVER);
	if (end_b == 0 || part < 0 || part >= NSERIES + NSTATES) {
		goto out;
	}
	n = snprintf(buf, len, "{\"step\":%d,\"end\":%u,\"%s\":", STEP_S,
		     (unsigned int)(end_b * STEP_S), history_part_key(part));
	if (part >= NSERIES) {
		int k = part - NSERIES;

		if (n + SLOTS + 4 > len) {
			ret = -ENOMEM;
			goto out;
		}
		buf[n++] = '"';
		for (uint32_t b = end_b - SLOTS + 1, i = 0; i < SLOTS; b++, i++) {
			buf[n++] = st_slot[k][b % SLOTS];
		}
		buf[n++] = '"';
	} else {
		bool any = part < SOIL1;

		for (int i = 0; i < SLOTS && !any; i++) {
			any = slot[part][i] != NONE;
		}
		if (!any) {
			ret = 0; /* soil or gas sensor without a reading in the 24 h: nothing to send */
			goto out;
		}
		buf[n++] = '[';
		for (uint32_t b = end_b - SLOTS + 1, i = 0; i < SLOTS && n < len; b++, i++) {
			if (i > 0) {
				buf[n++] = ',';
			}
			n += put_value(buf + n, len - n, *at(part, b), series[part].decimals);
		}
		if (n + 3 > len) {
			ret = -ENOMEM;
			goto out;
		}
		buf[n++] = ']';
	}
	buf[n++] = '}';
	buf[n] = '\0';
	ret = n;
out:
	k_mutex_unlock(&lock);
	return ret;
}

/* Parts that are sent on every publish, as a bit mask (soilN and gas only with data) */
uint32_t history_core_mask(void)
{
	return BIT_MASK(NSERIES + NSTATES) & ~(BIT_MASK(NSERIES - SOIL1) << SOIL1);
}

void history_sent(void)
{
	dirty = false;
}

/* Value of "key":<number> in json, 0 if missing */
static uint32_t json_uint(const char *json, const char *key)
{
	const char *p = strstr(json, key);

	return p ? (uint32_t)strtoul(p + strlen(key), NULL, 10) : 0;
}

void history_restore(char *json, size_t len)
{
	uint32_t step, end, now, filled = 0;

	json[len] = '\0';
	step = json_uint(json, "\"step\":");
	end = json_uint(json, "\"end\":") / STEP_S;
	if (step != STEP_S || end == 0) {
		LOG_WRN("Retained history ignored (step %u)", (unsigned int)step);
		return;
	}

	now = wallclock_unix(k_uptime_seconds());
	if (now != 0 && end > now / STEP_S) {
		LOG_WRN("Retained history ignored (ends in the future)");
		return;
	}

	k_mutex_lock(&lock, K_FOREVER);
	/* The parts arrive in any order and an unused series (soilN) keeps its old
	 * retained part for days: always move on to the newest end, otherwise the
	 * newer values of the other series fell outside the window and were lost.
	 */
	if (end > end_b) {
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
