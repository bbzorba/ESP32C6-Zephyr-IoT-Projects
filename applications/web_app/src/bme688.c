/*
 * BME688 environmental sensor on I2C0 (SDA GPIO6, SCL GPIO7).
 *
 * Zephyr's bosch,bme680 driver reads temperature, humidity and pressure
 * correctly on the BME688 (same chip ID and registers). Its gas resistance
 * is NOT valid on the BME688: the driver uses the BME680's run_gas bit, gas
 * registers (0x2A/0x2B) and formula. So read_gas() does it here, once per
 * GAS_PERIOD_S right after a normal reading (bme688_gas.h).
 *
 * Also works for a BME680 (e.g. a CJMCU-680 board): same driver, but no gas.
 *
 * The overlay declares the sensor at both possible addresses (0x76 and
 * 0x77); whichever one answers is used. A missing sensor is looked for again
 * every 30 s, so it can be connected while the hub runs.
 *
 * A sensor that answered before and then failed gets an I2C bus clear and a
 * soft reset before the driver is initialised again: the driver never resets
 * the chip, and neither does a hub reboot (the sensor keeps its 3.3 V), so a
 * hung sensor would stay hung until the next power cut. Not recoverable from
 * here: a glitch on CS switches the chip to SPI until its power is removed.
 */

#include <errno.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/i2c.h>
#include <math.h>
#include <zephyr/logging/log.h>

#include "app.h"
#include "bme688_gas.h"

LOG_MODULE_REGISTER(bme688, LOG_LEVEL_INF);

#define BME_DEV(node) DEVICE_DT_GET(node),
#define BME_I2C(node) I2C_DT_SPEC_GET(node),
static const struct device *const candidates[] = {
	DT_FOREACH_STATUS_OKAY(bosch_bme680, BME_DEV)
};
static const struct i2c_dt_spec buses[] = {
	DT_FOREACH_STATUS_OKAY(bosch_bme680, BME_I2C)
};

/* Gas control register. The driver sets run_gas (0x10) at init, so every
 * reading also heats the gas plate to 320 C for ~200 ms: that warms the
 * chip (temperature reads high, humidity low) and slows each read. So the
 * heater is switched off after every (re)init and only on in read_gas().
 */
#define REG_MEAS_STATUS 0x1d
#define ST_BUSY        0x60     /* gas or any measurement running; bit 7 (new data) stays set from the one before */
#define REG_GAS_R      0x2c     /* BME688 only */
#define REG_RES_HEAT_0 0x5a
#define REG_GAS_WAIT_0 0x64
#define REG_CTRL_GAS_1 0x71
#define REG_CTRL_HUM   0x72
#define REG_CTRL_MEAS  0x74
#define REG_CAL_GH     0xeb
#define REG_VARIANT    0xf0
#define VARIANT_BME688 1
#define RUN_GAS        0x20
#define GAS_TEMP_C     320      /* Bosch's usual setting for VOCs */
#define GAS_HEAT_MS    150
#define GAS_PERIOD_S   55       /* every 6th reading (60 s), so each state message has a new value */
#define GAS_RETRY_S    3600     /* after a failure */
#define REG_SOFT_RESET 0xe0
#define CMD_SOFT_RESET 0xb6
#define SOFT_RESET_MS  10       /* start-up time is 2 ms */

static const struct device *sensor;     /* the one that answers, NULL = none */
static bool lost;                       /* answered before, then failed */
static bool answered;                   /* read OK since boot */
static uint32_t calls;
static struct bme688_diag diag;         /* sampler thread writes, HTTP reads */
static uint32_t fails_at_ok;            /* diag.fails at the last good read */
static const struct i2c_dt_spec *bus;   /* of the sensor */
static uint32_t gas_ohm;                /* last gas value, 0 = none */
static uint32_t gas_due_s;              /* uptime of the next gas measurement */

void bme688_diag_get(struct bme688_diag *d)
{
	*d = diag;
}

static void read_failed(int err)
{
	diag.err = err;
	diag.err_at = k_uptime_seconds();
	diag.fails++;
	sensor = NULL;
	lost = true;
	calls = 0;      /* look for it on the next tick */
}

/* Brings a hung sensor back to its power-on state. Failures are ignored: the
 * address may be the unused one, and the probe that follows decides.
 */
static void reset_chip(const struct i2c_dt_spec *spec)
{
	if (i2c_reg_write_byte_dt(spec, REG_SOFT_RESET, CMD_SOFT_RESET) == 0) {
		k_msleep(SOFT_RESET_MS);
	}
}

/* Looks for the sensor on every SENSOR_PROBE_TICKS-th call while it is
 * missing, so it can be plugged in (or re-seated) without a reset.
 */
static const struct device *find_sensor(void)
{
	if (sensor != NULL || calls++ % SENSOR_PROBE_TICKS != 0) {
		return sensor;
	}
	if (!answered) {
		/* Also after a hub reboot: the sensor may have hung before it */
		lost = true;
	}
	if (lost) {
		(void)i2c_recover_bus(buses[0].bus);
		k_msleep(1);    /* the controller clocks the bus free on its own */
	}
	for (size_t i = 0; i < ARRAY_SIZE(candidates); i++) {
		if (lost) {
			reset_chip(&buses[i]);
		}
		if (sensor_probe(candidates[i], lost)) {
			sensor = candidates[i];
			bus = &buses[i];
			lost = false;
			if (i2c_reg_write_byte_dt(&buses[i], REG_CTRL_GAS_1, 0x00) != 0) {
				LOG_WRN("Could not switch the gas heater off");
			}
			LOG_INF("BME688/BME680 found: %s (gas heater off)", sensor->name);
			return sensor;
		}
	}
	if (diag.err == 0) {
		diag.err = -ENODEV;
		diag.err_at = k_uptime_seconds();
	}
	if (calls == 1) {
		LOG_WRN("No BME688 on I2C0 (0x76/0x77), retrying every %d s",
			SENSOR_PROBE_TICKS * SAMPLE_PERIOD_S);
	}
	return NULL;
}

/* One reading with the gas heater on. 0 or a GAS_* reason (diag.gas_err) */
static int gas_measure(uint32_t *ohm)
{
	uint8_t e[4], z[3], g[2], var = 0, meas = 0, st = ST_BUSY, hum = 0;
	struct bme688_gas_cal cal;

	if (i2c_reg_read_byte_dt(bus, REG_VARIANT, &var) != 0 || i2c_burst_read_dt(bus, REG_CAL_GH, e, sizeof(e)) != 0 ||
	    i2c_burst_read_dt(bus, 0x00, z, sizeof(z)) != 0 || i2c_reg_read_byte_dt(bus, REG_CTRL_MEAS, &meas) != 0) {
		return GAS_ERR_BUS;
	}
	if (var != VARIANT_BME688) {
		return GAS_ERR_VARIANT;
	}
	cal = bme688_gas_cal(e, z);
	if (i2c_reg_write_byte_dt(bus, REG_RES_HEAT_0, bme688_res_heat(&cal, GAS_TEMP_C, 25)) != 0 ||
	    i2c_reg_write_byte_dt(bus, REG_GAS_WAIT_0, bme688_gas_wait(GAS_HEAT_MS)) != 0 ||
	    i2c_reg_write_byte_dt(bus, REG_CTRL_GAS_1, RUN_GAS) != 0 ||
	    i2c_reg_write_byte_dt(bus, REG_CTRL_MEAS, (meas & 0xfc) | 1) != 0) {
		return GAS_ERR_BUS;
	}
	k_msleep(GAS_HEAT_MS);
	for (int i = 0; i < 30 && (st & ST_BUSY); i++) {
		k_msleep(10);
		if (i2c_reg_read_byte_dt(bus, REG_MEAS_STATUS, &st) != 0) {
			return GAS_ERR_BUS;
		}
	}
	if (i2c_burst_read_dt(bus, REG_GAS_R, g, sizeof(g)) != 0 || i2c_reg_read_byte_dt(bus, REG_CTRL_HUM, &hum) != 0) {
		return GAS_ERR_BUS;
	}
	if (hum == 0) {
		return GAS_ERR_RESTART; /* power-on value: the supply can't feed the heater */
	}
	if (st & ST_BUSY) {
		return GAS_ERR_TIMEOUT;
	}
	diag.gas_raw = g[0] << 8 | g[1];
	*ohm = bme688_gas_ohm(g);
	return *ohm != 0 ? 0 : GAS_ERR_COLD;
}

/* After a normal reading, so the heat can't change its values */
static void read_gas(void)
{
	uint32_t now = k_uptime_seconds();

	if (now < gas_due_s) {
		return;
	}
	gas_ohm = 0;
	diag.gas_err = gas_measure(&gas_ohm);
	gas_due_s = now + (diag.gas_err == 0 || diag.gas_err == GAS_ERR_COLD ? GAS_PERIOD_S : GAS_RETRY_S);
	if (i2c_reg_write_byte_dt(bus, REG_CTRL_GAS_1, 0x00) != 0 || diag.gas_err == GAS_ERR_RESTART ||
	    diag.gas_err == GAS_ERR_TIMEOUT) {
		LOG_WRN("BME688 gas measurement failed (%d)", diag.gas_err);
		sensor = NULL;  /* set it up again on the next tick */
		lost = true;
		calls = 0;
	}
}

/* Saturation vapour pressure (Magnus, hPa) */
static double svp(double t)
{
	return 6.112 * exp(17.62 * t / (243.12 + t));
}

/* Board heat makes the sensor warmer than the room. Shift the temperature
 * by CONFIG_APP_BME_TEMP_OFFSET_CENTI and recompute the relative humidity
 * for that temperature (same water content, different saturation).
 */
static void apply_temp_offset(struct readings *r)
{
	double t_air;

	if (CONFIG_APP_BME_TEMP_OFFSET_CENTI == 0) {
		return;
	}
	t_air = r->temp_c + CONFIG_APP_BME_TEMP_OFFSET_CENTI / 100.0;
	r->humidity = CLAMP(r->humidity * svp(r->temp_c) / svp(t_air), 0.0, 100.0);
	r->temp_c = t_air;
}

/* Stored calibration (calib.c). Two-point mode (a gain is set): linear
 * T and RH, pressure offset. Otherwise: temperature shift with the humidity
 * recomputed for it (as for the board-heat offset), then RH and pressure
 * offsets.
 */
void bme688_apply_calib(struct readings *r)
{
	struct calib c;
	double t_new;

	calib_get(&c, NULL);
	if (c.bme_t_gain_e4 != 0 || c.bme_rh_gain_e4 != 0) {
		/* two-point linear calibration (indoor + outdoor reference) */
		double gt = c.bme_t_gain_e4 ? c.bme_t_gain_e4 / 10000.0 : 1.0;
		double gh = c.bme_rh_gain_e4 ? c.bme_rh_gain_e4 / 10000.0 : 1.0;

		r->temp_c = gt * r->raw_temp_c + c.bme_t_c100 / 100.0;
		r->humidity = CLAMP(gh * r->raw_humidity + c.bme_rh_c100 / 100.0, 0.0, 100.0);
		r->pressure_hpa = r->raw_pressure_hpa + c.bme_p_c100 / 100.0;
		return;
	}
	if (c.bme_t_c100 != 0) {
		t_new = r->raw_temp_c + c.bme_t_c100 / 100.0;
		r->humidity = r->raw_humidity * svp(r->raw_temp_c) / svp(t_new);
		r->temp_c = t_new;
	} else {
		r->temp_c = r->raw_temp_c;
		r->humidity = r->raw_humidity;
	}
	r->humidity = CLAMP(r->humidity + c.bme_rh_c100 / 100.0, 0.0, 100.0);
	r->pressure_hpa = r->raw_pressure_hpa + c.bme_p_c100 / 100.0;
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
		LOG_WRN("BME688 read failed (%d), resetting it", ret);
		read_failed(ret);
		return ret;
	}

	sensor_channel_get(dev, SENSOR_CHAN_AMBIENT_TEMP, &temp);
	sensor_channel_get(dev, SENSOR_CHAN_HUMIDITY, &hum);
	sensor_channel_get(dev, SENSOR_CHAN_PRESS, &press);

	r->temp_c = sensor_value_to_double(&temp);
	r->humidity = sensor_value_to_double(&hum);
	r->pressure_hpa = sensor_value_to_double(&press) * 10.0; /* driver reports kPa */
	apply_temp_offset(r);
	r->raw_temp_c = r->temp_c;
	r->raw_humidity = r->humidity;
	r->raw_pressure_hpa = r->pressure_hpa;
	bme688_apply_calib(r);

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
		read_failed(-ERANGE);
		return -ERANGE;
	}
	if (diag.fails != fails_at_ok) {
		fails_at_ok = diag.fails;
		diag.recoveries++;
		LOG_INF("BME688 reads again after a failure");
	}
	answered = true;
	read_gas();
	r->gas_ohm = gas_ohm;
	return 0;
}
