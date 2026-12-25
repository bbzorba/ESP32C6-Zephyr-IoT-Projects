/*
 * Sensor calibration: stored offsets (Zephyr settings on NVS, partition
 * "storage") and the BME688 auto routine.
 *
 * - BME688: temperature, humidity and pressure offsets, applied in
 *   bme688_apply_calib(). The gas value is only compared with its own
 *   last 24 h (website), so there is no gas baseline to reset.
 * - SCD40: temperature offset (0..20 C) and ASC on/off are kept here and
 *   re-sent by scd40.c after every sensor (re)init; they are never written
 *   to the sensor's EEPROM. Forced recalibration: POST /api/co2/calibrate.
 * - Auto routine: averages BME688 (raw) and a reference over 30 sampler
 *   ticks (5 min), then stores the difference, clamped to the limits in
 *   app.h. The reference is the SCD40 T/RH unless explicit values are given.
 *
 * Every change is logged. Writes come from the authenticated API only.
 */

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>

#include "app.h"

LOG_MODULE_REGISTER(calib, LOG_LEVEL_INF);

#define CAL_TICKS      30       /* 5 min of 10 s ticks */
#define CAL_MIN_TICKS  24
#define CAL_KEY        "hub/cal"

static struct calib cal;
static uint32_t gen;
static K_MUTEX_DEFINE(lock);

static struct {
	bool active;
	struct calib_ref ref;
	uint32_t ticks, n_t, n_rh, n_p;
	double sum_bt, sum_rt;              /* BME688 raw T, reference T */
	double sum_bt_rh, sum_brh, sum_rrh; /* raw T and RH, reference RH */
	double sum_bp;                      /* raw pressure */
} job;
static char result[96] = "none";

static int set_cb(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	struct calib c;

	if (strcmp(name, "cal") == 0 && len == sizeof(c) &&
	    read_cb(cb_arg, &c, sizeof(c)) == sizeof(c)) {
		cal = c;
	}
	return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(hub, "hub", NULL, set_cb, NULL, NULL);

static void save_locked(void)
{
	int ret = settings_save_one(CAL_KEY, &cal, sizeof(cal));

	if (ret) {
		LOG_ERR("Calibration not stored (%d)", ret);
	}
	gen++;
}

static double svp(double t)
{
	return 6.112 * exp(17.62 * t / (243.12 + t));
}

static int16_t to_c100(double v, double lim, bool *clamped)
{
	if (v > lim) {
		v = lim;
		*clamped = true;
	} else if (v < -lim) {
		v = -lim;
		*clamped = true;
	}
	return (int16_t)lround(v * 100.0);
}

void calib_init(void)
{
	int ret = settings_subsys_init();

	if (ret == 0) {
		ret = settings_load_subtree("hub");
	}
	if (ret) {
		LOG_ERR("Calibration storage unavailable (%d)", ret);
		return;
	}
	LOG_INF("Calibration: BME688 dT %d dRH %d dP %d (1/100), gains T %d RH %d (1/10000), "
		"SCD40 dT %s, ASC %s",
		cal.bme_t_c100, cal.bme_rh_c100, cal.bme_p_c100, cal.bme_t_gain_e4, cal.bme_rh_gain_e4,
		cal.scd_t_set ? "set" : "sensor default",
		cal.asc_set ? (cal.asc_on ? "on" : "off") : "sensor default");
}

void calib_get(struct calib *out, uint32_t *g)
{
	k_mutex_lock(&lock, K_FOREVER);
	*out = cal;
	if (g != NULL) {
		*g = gen;
	}
	k_mutex_unlock(&lock);
}

static bool bad(const double *v, double lo, double hi)
{
	return v != NULL && (isnan(*v) || *v < lo || *v > hi);
}

int calib_set(const double *bt, const double *brh, const double *bp, const double *st,
	      const bool *asc)
{
	if (bad(bt, -CALIB_MAX_T, CALIB_MAX_T) || bad(brh, -CALIB_MAX_RH, CALIB_MAX_RH) ||
	    bad(bp, -CALIB_MAX_P, CALIB_MAX_P) || bad(st, 0.0, CALIB_SCD_T_MAX)) {
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	if (bt != NULL) {
		cal.bme_t_c100 = (int16_t)lround(*bt * 100.0);
	}
	if (brh != NULL) {
		cal.bme_rh_c100 = (int16_t)lround(*brh * 100.0);
	}
	if (bp != NULL) {
		cal.bme_p_c100 = (int16_t)lround(*bp * 100.0);
	}
	if (st != NULL) {
		cal.scd_t_c100 = (uint16_t)lround(*st * 100.0);
		cal.scd_t_set = true;
	}
	if (asc != NULL) {
		cal.asc_set = true;
		cal.asc_on = *asc;
	}
	save_locked();
	LOG_INF("Calibration set: BME688 dT %d dRH %d dP %d (1/100), SCD40 dT %u%s (1/100), ASC %s",
		cal.bme_t_c100, cal.bme_rh_c100, cal.bme_p_c100, cal.scd_t_c100,
		cal.scd_t_set ? "" : " (unused)", cal.asc_set ? (cal.asc_on ? "on" : "off") : "default");
	k_mutex_unlock(&lock);
	return 0;
}

int calib_set_gains(const double *tg, const double *rhg)
{
	/* 0 switches a gain off (offset-only mode when both are 0) */
	if ((tg != NULL && *tg != 0.0 && bad(tg, CALIB_GAIN_MIN, CALIB_GAIN_MAX)) ||
	    (rhg != NULL && *rhg != 0.0 && bad(rhg, CALIB_GAIN_MIN, CALIB_GAIN_MAX))) {
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	if (tg != NULL) {
		cal.bme_t_gain_e4 = (int16_t)lround(*tg * 10000.0);
	}
	if (rhg != NULL) {
		cal.bme_rh_gain_e4 = (int16_t)lround(*rhg * 10000.0);
	}
	save_locked();
	LOG_INF("Calibration set: BME688 gains T %d RH %d (1/10000)",
		cal.bme_t_gain_e4, cal.bme_rh_gain_e4);
	k_mutex_unlock(&lock);
	return 0;
}

int calib_reset_bme(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	cal.bme_t_c100 = cal.bme_rh_c100 = cal.bme_p_c100 = 0;
	cal.bme_t_gain_e4 = cal.bme_rh_gain_e4 = 0;
	job.active = false;
	save_locked();
	snprintf(result, sizeof(result), "BME688 offsets reset");
	LOG_INF("BME688 calibration offsets reset");
	k_mutex_unlock(&lock);
	return 0;
}

int calib_auto_start(const struct calib_ref *ref)
{
	struct readings r;

	if (bad(ref->have_t ? &ref->t : NULL, -40, 85) ||
	    bad(ref->have_rh ? &ref->rh : NULL, 0, 100) ||
	    bad(ref->have_p ? &ref->p : NULL, 300, 1100)) {
		return -EINVAL;
	}
	sensors_get(&r);
	if (r.env_state != 0) {
		return -ENODEV;
	}
	if (!(r.co2_state == 0 && r.scd_rht_ok) && !ref->have_t && !ref->have_rh && !ref->have_p) {
		return -ENOTSUP;        /* nothing to compare against */
	}
	k_mutex_lock(&lock, K_FOREVER);
	memset(&job, 0, sizeof(job));
	job.active = true;
	job.ref = *ref;
	snprintf(result, sizeof(result), "running");
	LOG_INF("BME688 auto calibration started (5 min; ref T:%s RH:%s P:%s)",
		ref->have_t ? "given" : "SCD40", ref->have_rh ? "given" : "SCD40",
		ref->have_p ? "given" : "none");
	k_mutex_unlock(&lock);
	return 0;
}

static void finish_locked(void)
{
	bool clamped = false;

	job.active = false;
	if (job.ticks < CAL_MIN_TICKS || (job.n_t < CAL_MIN_TICKS && job.n_rh < CAL_MIN_TICKS &&
					  job.n_p < CAL_MIN_TICKS)) {
		snprintf(result, sizeof(result), "failed: too few samples");
		LOG_WRN("BME688 auto calibration failed: too few valid samples");
		return;
	}
	if (job.n_t >= CAL_MIN_TICKS) {
		cal.bme_t_gain_e4 = cal.bme_rh_gain_e4 = 0; /* auto = offset-only mode */
		cal.bme_t_c100 = to_c100(job.sum_rt / job.n_t - job.sum_bt / job.n_t,
					 CALIB_AUTO_MAX_T, &clamped);
	}
	if (job.n_rh >= CAL_MIN_TICKS) {
		/* BME humidity as it reads with the (new) temperature offset */
		double bt = job.sum_bt_rh / job.n_rh;
		double brh = job.sum_brh / job.n_rh * svp(bt) / svp(bt + cal.bme_t_c100 / 100.0);

		cal.bme_rh_c100 = to_c100(job.sum_rrh / job.n_rh - brh, CALIB_AUTO_MAX_RH, &clamped);
	}
	if (job.n_p >= CAL_MIN_TICKS) {
		cal.bme_p_c100 = to_c100(job.ref.p - job.sum_bp / job.n_p, CALIB_MAX_P, &clamped);
	}
	save_locked();
	snprintf(result, sizeof(result), "ok%s: dT %d dRH %d dP %d (1/100)",
		 clamped ? " (clamped)" : "", cal.bme_t_c100, cal.bme_rh_c100, cal.bme_p_c100);
	LOG_INF("BME688 auto calibration done: dT %d dRH %d dP %d (1/100)%s", cal.bme_t_c100,
		cal.bme_rh_c100, cal.bme_p_c100, clamped ? ", CLAMPED" : "");
}

void calib_tick(const struct readings *r)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (job.active) {
		job.ticks++;
		if (r->env_state == 0) {
			bool scd = r->co2_state == 0 && r->scd_rht_ok;

			if (job.ref.have_t || scd) {
				job.sum_bt += r->raw_temp_c;
				job.sum_rt += job.ref.have_t ? job.ref.t : r->scd_temp_c;
				job.n_t++;
			}
			if (job.ref.have_rh || scd) {
				job.sum_bt_rh += r->raw_temp_c;
				job.sum_brh += r->raw_humidity;
				job.sum_rrh += job.ref.have_rh ? job.ref.rh : r->scd_humidity;
				job.n_rh++;
			}
			if (job.ref.have_p) {
				job.sum_bp += r->raw_pressure_hpa;
				job.n_p++;
			}
		}
		if (job.ticks >= CAL_TICKS) {
			finish_locked();
		}
	}
	k_mutex_unlock(&lock);
}

static void c100(char *b, size_t n, int v)
{
	snprintf(b, n, "%s%d.%02d", v < 0 ? "-" : "", abs(v) / 100, abs(v) % 100);
}

int calib_encode(char *buf, size_t len)
{
	struct readings r;
	char a[11][12];
	int n;

	sensors_get(&r);
	k_mutex_lock(&lock, K_FOREVER);
	c100(a[0], sizeof(a[0]), cal.bme_t_c100);
	c100(a[1], sizeof(a[1]), cal.bme_rh_c100);
	c100(a[2], sizeof(a[2]), cal.bme_p_c100);
	c100(a[3], sizeof(a[3]), cal.scd_t_c100);
	c100(a[4], sizeof(a[4]), (int)lround(r.raw_temp_c * 100));
	c100(a[5], sizeof(a[5]), (int)lround(r.raw_humidity * 100));
	c100(a[6], sizeof(a[6]), (int)lround(r.raw_pressure_hpa * 100));
	c100(a[7], sizeof(a[7]), (int)lround(r.scd_temp_c * 100));
	c100(a[8], sizeof(a[8]), (int)lround(r.scd_humidity * 100));
	snprintf(a[9], sizeof(a[9]), "%d.%04d", cal.bme_t_gain_e4 / 10000, abs(cal.bme_t_gain_e4) % 10000);
	snprintf(a[10], sizeof(a[10]), "%d.%04d", cal.bme_rh_gain_e4 / 10000, abs(cal.bme_rh_gain_e4) % 10000);
	n = snprintf(buf, len,
		     "{\"bme_t\":%s,\"bme_rh\":%s,\"bme_p\":%s,\"bme_t_gain\":%s,\"bme_rh_gain\":%s,"
		     "\"scd_t_set\":%s,\"scd_t\":%s,"
		     "\"asc_set\":%s,\"asc\":%s,\"running\":%s,\"progress\":%u,\"total\":%d,"
		     "\"result\":\"%s\",\"raw_t\":%s,\"raw_rh\":%s,\"raw_p\":%s,"
		     "\"scd_temp\":%s,\"scd_rh\":%s}",
		     a[0], a[1], a[2], a[9], a[10], cal.scd_t_set ? "true" : "false", a[3],
		     cal.asc_set ? "true" : "false", cal.asc_on ? "true" : "false",
		     job.active ? "true" : "false", job.ticks, CAL_TICKS, result,
		     a[4], a[5], a[6], a[7], a[8]);
	k_mutex_unlock(&lock);
	return (n < 0 || (size_t)n >= len) ? -ENOMEM : 0;
}
