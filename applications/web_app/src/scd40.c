/*
 * SCD40 CO2 sensor on I2C0 (address 0x62), next to the BME688.
 *
 * Zephyr's sensirion,scd40 driver runs the sensor in periodic mode: it
 * measures every 5 s by itself, and sensor_sample_fetch() only reads when a
 * new measurement is ready (otherwise it keeps the last one), so this never
 * waits on the sensor. The first measurement takes about 5 s after power-up;
 * until then CO2 reads 0, reported as "no reading yet".
 *
 * Accuracy (datasheet): +-(50 ppm + 5 % of reading) from 400 to 2000 ppm.
 * - Pressure compensation: the reading depends on air pressure (the sensor
 *   assumes sea level, about 1013 hPa). Each sample passes the BME688's
 *   pressure, or CONFIG_APP_SCD40_PRESSURE_HPA while there is no BME688.
 * - Automatic self-calibration (on by default) needs fresh air (~420 ppm)
 *   at least once a week. A forced recalibration to a known value can be
 *   requested with scd40_calibrate() after the sensor has been in fresh air
 *   for 3+ minutes; it runs here, on the sampler thread, so it never
 *   overlaps a read.
 *
 * Like the BME688, a missing sensor is looked for again every 30 s, so it can
 * be connected while the hub runs.
 */

#include <errno.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/scd4x.h>
#include <zephyr/logging/log.h>

#include "app.h"

LOG_MODULE_REGISTER(scd40, LOG_LEVEL_INF);

#define SCD_DEV(node) DEVICE_DT_GET(node),
static const struct device *const candidates[] = {
	DT_FOREACH_STATUS_OKAY(sensirion_scd40, SCD_DEV)
};

static const struct device *sensor;     /* NULL = not found (sampler thread) */
static bool lost;                       /* answered before, then failed */
static int pressure_set;                /* hPa last sent to the sensor */
static uint32_t calls;
static uint32_t applied_gen = UINT32_MAX;       /* calib.c generation sent to the sensor */
static atomic_t cal_target;             /* ppm to recalibrate to, 0 = none */
static char cal_result[48] = "none";
static K_MUTEX_DEFINE(lock);            /* guards cal_result */

/* Looks for the sensor on every SENSOR_PROBE_TICKS-th call while it is
 * missing. A fresh driver init restarts periodic measurement, which a sensor
 * that lost power would not resume by itself.
 */
static const struct device *find_sensor(void)
{
	if (sensor != NULL || calls++ % SENSOR_PROBE_TICKS != 0) {
		return sensor;
	}
	for (size_t i = 0; i < ARRAY_SIZE(candidates); i++) {
		if (sensor_probe(candidates[i], lost)) {
			sensor = candidates[i];
			lost = false;
			pressure_set = 0;       /* its settings are lost with power */
			applied_gen = UINT32_MAX;       /* so are the stored calibration settings */
			LOG_INF("SCD40 found: %s", sensor->name);
			return sensor;
		}
	}
	if (calls == 1) {
		LOG_WRN("No SCD40 on I2C0 (0x62), retrying every %d s",
			SENSOR_PROBE_TICKS * SAMPLE_PERIOD_S);
	}
	return NULL;
}

static void set_result(const char *fmt, int a, int b)
{
	k_mutex_lock(&lock, K_FOREVER);
	snprintf(cal_result, sizeof(cal_result), fmt, a, b);
	k_mutex_unlock(&lock);
}

static void run_calibration(const struct device *dev, int target)
{
	uint16_t corr = 0;
	int ret = scd4x_forced_recalibration(dev, target, &corr);

	if (ret == 0) {
		LOG_INF("CO2 recalibrated to %d ppm (correction %d ppm)", target, (int16_t)corr);
		set_result("%d ppm, corrected by %d ppm", target, (int16_t)corr);
	} else {
		/* The driver leaves the sensor idle after a failed FRC. Setting
		 * an attribute restarts periodic measurement.
		 */
		const struct sensor_value on = { .val1 = 1 };

		LOG_ERR("CO2 recalibration to %d ppm failed (%d)", target, ret);
		set_result("failed (%d), target %d ppm", ret, target);
		(void)sensor_attr_set(dev, SENSOR_CHAN_CO2,
				      (enum sensor_attribute)SENSOR_ATTR_SCD4X_AUTOMATIC_CALIB_ENABLE, &on);
	}
	pressure_set = 0;       /* send the pressure again */
}

/* Ambient pressure for the CO2 compensation: the BME688's, or the default */
static void update_pressure(const struct device *dev, const struct readings *r)
{
	int hpa = r->env_state == 0 ? (int)(r->pressure_hpa + 0.5) : CONFIG_APP_SCD40_PRESSURE_HPA;
	struct sensor_value v = { .val1 = hpa };

	if (hpa == pressure_set || hpa < 700 || hpa > 1200) {
		return;
	}
	if (sensor_attr_set(dev, SENSOR_CHAN_CO2,
			    (enum sensor_attribute)SENSOR_ATTR_SCD4X_AMBIENT_PRESSURE, &v) == 0) {
		pressure_set = hpa;
	}
}

/* Sends the stored temperature offset / ASC state (calib.c) to the sensor
 * when they changed or after (re)init. They are never persisted into the
 * sensor's EEPROM (no wear): the hub re-sends them from its own storage.
 * Untouched settings keep the sensor's own defaults.
 */
static void apply_calib(const struct device *dev)
{
	struct calib c;
	uint32_t gen;

	calib_get(&c, &gen);
	if (gen == applied_gen) {
		return;
	}
	applied_gen = gen;
	if (c.scd_t_set) {
		struct sensor_value v = { .val1 = c.scd_t_c100 / 100,
					  .val2 = (c.scd_t_c100 % 100) * 10000 };

		if (sensor_attr_set(dev, SENSOR_CHAN_CO2,
				    (enum sensor_attribute)SENSOR_ATTR_SCD4X_TEMPERATURE_OFFSET, &v)) {
			LOG_ERR("SCD40 temperature offset not set");
		} else {
			LOG_INF("SCD40 temperature offset %u.%02u C", c.scd_t_c100 / 100,
				c.scd_t_c100 % 100);
		}
	}
	if (c.asc_set) {
		struct sensor_value v = { .val1 = c.asc_on ? 1 : 0 };

		if (sensor_attr_set(dev, SENSOR_CHAN_CO2,
				    (enum sensor_attribute)SENSOR_ATTR_SCD4X_AUTOMATIC_CALIB_ENABLE, &v)) {
			LOG_ERR("SCD40 ASC state not set");
		} else {
			LOG_INF("SCD40 ASC %s", c.asc_on ? "on" : "off");
		}
	}
	pressure_set = 0;
}

int scd40_read(struct readings *r)
{
	const struct device *dev = find_sensor();
	struct sensor_value co2;
	int target, ret;

	if (dev == NULL) {
		return -ENODEV;
	}

	target = atomic_set(&cal_target, 0);
	if (target != 0) {
		run_calibration(dev, target);
		return -EAGAIN;         /* measurements restart, next reading in ~5 s */
	}

	apply_calib(dev);
	update_pressure(dev, r);

	ret = sensor_sample_fetch(dev);
	if (ret) {
		/* Off the bus: look for it again (with a fresh driver init) */
		LOG_WRN("SCD40 read failed (%d), looking for it again", ret);
		sensor = NULL;
		lost = true;
		calls = 0;
		return ret;
	}
	sensor_channel_get(dev, SENSOR_CHAN_CO2, &co2);
	if (co2.val1 <= 0) {
		return -EAGAIN;         /* first measurement not ready yet */
	}
	{
		struct sensor_value t, h;

		if (sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &t) == 0 &&
		    sensor_channel_get(dev, SENSOR_CHAN_HUMIDITY, &h) == 0) {
			r->scd_temp_c = sensor_value_to_double(&t);
			r->scd_humidity = sensor_value_to_double(&h);
			r->scd_rht_ok = true;
		}
	}
	r->co2_ppm = co2.val1;
	return 0;
}

int scd40_calibrate(int target_ppm)
{
	if (target_ppm < 400 || target_ppm > 2000) {
		return -EINVAL;
	}
	if (sensor == NULL) {
		return -ENODEV;
	}
	atomic_set(&cal_target, target_ppm);
	set_result("queued, target %d ppm", target_ppm, 0);
	return 0;
}

void scd40_status(char *buf, size_t len, int *pressure_hpa)
{
	k_mutex_lock(&lock, K_FOREVER);
	snprintf(buf, len, "%s", cal_result);
	k_mutex_unlock(&lock);
	*pressure_hpa = pressure_set;
}
