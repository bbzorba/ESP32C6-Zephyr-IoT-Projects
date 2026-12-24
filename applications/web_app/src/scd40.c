/*
 * SCD40 CO2 sensor on I2C0 (address 0x62), next to the BME688.
 *
 * Zephyr's driver runs the sensor in low-power periodic mode: it measures
 * every 30 s by itself (datasheet: 3.2 mA average instead of 15 mA with a
 * measurement every 5 s), still twice per MQTT publish. data_ready() tells
 * when a new one can be read, so this never waits on the sensor; without a
 * new one for 3 periods the sensor is initialised again. The first one takes
 * about 30 s after a (re)start; until then it reports "no reading yet".
 * The driver only offers the mode for sensirion,scd41, so the overlay uses
 * that compatible; the commands are the same on the SCD40.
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
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/scd4x.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "app.h"

LOG_MODULE_REGISTER(scd40, LOG_LEVEL_INF);

#define SCD_DEV(node) DEVICE_DT_GET(node),
static const struct device *const candidates[] = {
	DT_FOREACH_STATUS_OKAY(sensirion_scd41, SCD_DEV)
};

#define SCD_I2C(node) I2C_DT_SPEC_GET(node),
static const struct i2c_dt_spec candidates_i2c[] = {
	DT_FOREACH_STATUS_OKAY(sensirion_scd41, SCD_I2C)
};

#define SCD_CMD_DATA_READY 0xe4b8
#define STALE_MS           95000        /* 3 measurements (30 s) missed */
#define TEMP_OFFSET_MAX    2000         /* 20.00 C, the driver's limit */

static const struct i2c_dt_spec *sensor_i2c;
static int64_t new_ms;                  /* last new measurement, or the (re)start */
static bool have_sample;                /* one since the (re)start */
static const struct device *sensor;     /* NULL = not found (sampler thread) */
static bool lost;                       /* answered before, then failed */
static int pressure_set;                /* hPa last sent to the sensor */
static uint32_t calls;
static uint32_t applied_gen = UINT32_MAX;       /* calib.c generation sent to the sensor */
static atomic_t cal_target;             /* ppm to recalibrate to, 0 = none */
static char cal_result[48] = "none";
static K_MUTEX_DEFINE(lock);            /* guards cal_result */

/* The driver's old value must not be reported as a new one after a restart */
static void restarted(void)
{
	have_sample = false;
	new_ms = k_uptime_get();
}

/* Off the bus or not measuring: look for it again (with a fresh driver init) */
static void set_lost(void)
{
	sensor = NULL;
	lost = true;
	calls = 0;
}

/* 1 = a new measurement waits, 0 = not yet, < 0 = I2C error. The driver asks
 * the same in sensor_sample_fetch() but doesn't tell the result.
 */
static int data_ready(void)
{
	uint8_t cmd[2], rx[3];
	int ret;

	sys_put_be16(SCD_CMD_DATA_READY, cmd);
	ret = i2c_write_dt(sensor_i2c, cmd, sizeof(cmd));
	if (ret == 0) {
		k_msleep(1);
		ret = i2c_read_dt(sensor_i2c, rx, sizeof(rx));
	}
	if (ret) {
		return ret;
	}
	if (crc8(rx, 2, 0x31, 0xff, false) != rx[2]) {
		return -EIO;
	}
	return (sys_get_be16(rx) & 0x07ff) != 0;
}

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
			sensor_i2c = &candidates_i2c[i];
			restarted();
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
	restarted();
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
 * Untouched settings keep the sensor's own defaults. The driver stops the
 * measurement for a setting and doesn't start it again if that fails, so the
 * caller must initialise the sensor again after an error.
 */
static int apply_calib(const struct device *dev)
{
	struct calib c;
	uint32_t gen;
	int ret;

	calib_get(&c, &gen);
	if (gen == applied_gen) {
		return 0;
	}
	if (c.scd_t_set && c.scd_t_c100 > TEMP_OFFSET_MAX) {
		LOG_ERR("SCD40 temperature offset %u out of range, ignored", c.scd_t_c100);
	} else if (c.scd_t_set) {
		struct sensor_value v = { .val1 = c.scd_t_c100 / 100,
					  .val2 = (c.scd_t_c100 % 100) * 10000 };

		ret = sensor_attr_set(dev, SENSOR_CHAN_CO2,
				      (enum sensor_attribute)SENSOR_ATTR_SCD4X_TEMPERATURE_OFFSET, &v);
		if (ret) {
			LOG_ERR("SCD40 temperature offset not set (%d)", ret);
			return ret;
		}
		LOG_INF("SCD40 temperature offset %u.%02u C", c.scd_t_c100 / 100, c.scd_t_c100 % 100);
	}
	if (c.asc_set) {
		struct sensor_value v = { .val1 = c.asc_on ? 1 : 0 };

		ret = sensor_attr_set(dev, SENSOR_CHAN_CO2,
				      (enum sensor_attribute)SENSOR_ATTR_SCD4X_AUTOMATIC_CALIB_ENABLE, &v);
		if (ret) {
			LOG_ERR("SCD40 ASC state not set (%d)", ret);
			return ret;
		}
		LOG_INF("SCD40 ASC %s", c.asc_on ? "on" : "off");
	}
	applied_gen = gen;
	pressure_set = 0;
	new_ms = k_uptime_get();        /* the measurement was restarted */
	return 0;
}

int scd40_read(struct readings *r)
{
	const struct device *dev = find_sensor();
	struct sensor_value co2;
	int target, ready, ret;

	if (dev == NULL) {
		return -ENODEV;
	}

	target = atomic_set(&cal_target, 0);
	if (target != 0) {
		run_calibration(dev, target);
		return -EAGAIN;         /* measurements restart, next reading in ~30 s */
	}

	ret = apply_calib(dev);
	if (ret) {
		set_lost();
		return ret;
	}
	update_pressure(dev, r);

	ready = data_ready();
	ret = ready < 0 ? ready : ready ? sensor_sample_fetch(dev) : 0;
	if (ret) {
		LOG_WRN("SCD40 read failed (%d), looking for it again", ret);
		set_lost();
		return ret;
	}
	if (ready) {
		new_ms = k_uptime_get();
		have_sample = true;
	} else if (k_uptime_get() - new_ms > STALE_MS) {
		LOG_WRN("SCD40 stopped measuring, starting it again");
		set_lost();
		return -ETIMEDOUT;
	}
	sensor_channel_get(dev, SENSOR_CHAN_CO2, &co2);
	if (!have_sample || co2.val1 <= 0) {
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
