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
 * Like the BME688, the sensor is detected at boot: after wiring it, reset.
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

static const struct device *sensor;     /* set on the first read (sampler thread) */
static bool searched;
static atomic_t cal_target;             /* ppm to recalibrate to, 0 = none */
static int pressure_set;                /* hPa last sent to the sensor */
static char cal_result[48] = "none";
static K_MUTEX_DEFINE(lock);            /* guards cal_result */

static const struct device *find_sensor(void)
{
	if (!searched) {
		searched = true;
		for (size_t i = 0; i < ARRAY_SIZE(candidates); i++) {
			if (device_is_ready(candidates[i])) {
				sensor = candidates[i];
				LOG_INF("SCD40 found: %s", sensor->name);
				break;
			}
		}
		if (sensor == NULL) {
			LOG_WRN("No SCD40 on I2C0 (0x62). Check wiring, then reset");
		}
	}
	return sensor;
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

	update_pressure(dev, r);

	ret = sensor_sample_fetch(dev);
	if (ret) {
		LOG_WRN("SCD40 read failed (%d)", ret);
		return ret;
	}
	sensor_channel_get(dev, SENSOR_CHAN_CO2, &co2);
	if (co2.val1 <= 0) {
		return -EAGAIN;         /* first measurement not ready yet */
	}
	r->co2_ppm = co2.val1;
	return 0;
}

int scd40_calibrate(int target_ppm)
{
	if (target_ppm < 400 || target_ppm > 2000) {
		return -EINVAL;
	}
	if (!searched || sensor == NULL) {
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
