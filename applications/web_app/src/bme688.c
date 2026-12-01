/*
 * BME688 environmental sensor on I2C0 (SDA GPIO6, SCL GPIO7).
 *
 * Zephyr's bosch,bme680 driver reads temperature, humidity and pressure
 * correctly on the BME688 (same chip ID and registers). Its gas resistance
 * is NOT valid on the BME688: the driver uses the BME680's run_gas bit, gas
 * registers (0x2A/0x2B) and formula, while the BME688 needs 0x20, 0x2C/0x2D
 * and a different formula. So gas is not read here.
 *
 * The overlay declares the sensor at both possible addresses (0x76 and
 * 0x77); whichever one answers is used. A missing sensor is looked for again
 * every 30 s, so it can be connected while the hub runs.
 */

#include <errno.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include "app.h"

LOG_MODULE_REGISTER(bme688, LOG_LEVEL_INF);

#define BME_DEV(node) DEVICE_DT_GET(node),
static const struct device *const candidates[] = {
	DT_FOREACH_STATUS_OKAY(bosch_bme680, BME_DEV)
};

static const struct device *sensor;     /* the one that answers, NULL = none */
static bool lost;                       /* answered before, then failed */
static uint32_t calls;

/* Looks for the sensor on every SENSOR_PROBE_TICKS-th call while it is
 * missing, so it can be plugged in (or re-seated) without a reset.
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
			LOG_INF("BME688 found: %s", sensor->name);
			return sensor;
		}
	}
	if (calls == 1) {
		LOG_WRN("No BME688 on I2C0 (0x76/0x77), retrying every %d s",
			SENSOR_PROBE_TICKS * SAMPLE_PERIOD_S);
	}
	return NULL;
}

int bme688_read(struct readings *r)
{
	const struct device *dev = find_sensor();
	struct sensor_value temp, hum, press;
	int ret;

	if (dev == NULL) {
		return -ENODEV;
	}

	ret = sensor_sample_fetch(dev);
	if (ret) {
		/* Off the bus: look for it again (with a fresh driver init) */
		LOG_WRN("BME688 read failed (%d), looking for it again", ret);
		sensor = NULL;
		lost = true;
		calls = 0;
		return ret;
	}

	sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &temp);
	sensor_channel_get(dev, SENSOR_CHAN_HUMIDITY, &hum);
	sensor_channel_get(dev, SENSOR_CHAN_PRESS, &press);

	r->temp_c = sensor_value_to_double(&temp);
	r->humidity = sensor_value_to_double(&hum);
	r->pressure_hpa = sensor_value_to_double(&press) * 10.0; /* driver reports kPa */

	/* A disturbed bus (bad joint, unpowered module on SDA/SCL) reads as
	 * zeros or nonsense without an I2C error. Don't publish it: treat it as
	 * a failed read and re-initialise the sensor (calibration data too).
	 */
	if (r->pressure_hpa < 300.0 || r->pressure_hpa > 1100.0 ||
	    r->humidity < 0.0 || r->humidity > 100.0 ||
	    r->temp_c < -40.0 || r->temp_c > 85.0 ||
	    (r->temp_c == 0.0 && r->humidity == 0.0)) {
		LOG_WRN("BME688 values out of range (%d.%02d C, %d %%, %d hPa), re-initialising",
			(int)r->temp_c, abs((int)(r->temp_c * 100)) % 100, (int)r->humidity,
			(int)r->pressure_hpa);
		sensor = NULL;
		lost = true;
		calls = 0;
		return -EIO;
	}
	return 0;
}
