/*
 * Gas resistance of the BME688 (heater setting and formula from its datasheet and Bosch's BME68x driver).
 * Zephyr's bme680 driver only knows the BME680's gas registers. No Zephyr dependency: tests/bme688_gas_test.c.
 */
#ifndef BME688_GAS_H_
#define BME688_GAS_H_

#include <stdint.h>

struct bme688_gas_cal {
	int8_t gh1, gh3, res_heat_val;
	int16_t gh2;
	uint8_t res_heat_range;
};

/* e: registers 0xEB..0xEE, z: registers 0x00..0x02 */
static inline struct bme688_gas_cal bme688_gas_cal(const uint8_t e[4], const uint8_t z[3])
{
	return (struct bme688_gas_cal){
		.gh2 = (int16_t)(e[0] | e[1] << 8),
		.gh1 = (int8_t)e[2],
		.gh3 = (int8_t)e[3],
		.res_heat_val = (int8_t)z[0],
		.res_heat_range = (uint8_t)(z[2] >> 4 & 3),
	};
}

/* Register value for a heater temperature (C) at an ambient temperature (C) */
static inline uint8_t bme688_res_heat(const struct bme688_gas_cal *c, int target, double ambient)
{
	double v1 = c->gh1 / 16.0 + 49.0;
	double v2 = c->gh2 / 32768.0 * 0.0005 + 0.00235;
	double v3 = c->gh3 / 1024.0;
	double v5 = v1 * (1.0 + v2 * target) + v3 * ambient;
	double r = 3.4 * (v5 * (4.0 / (4.0 + c->res_heat_range)) * (1.0 / (1.0 + c->res_heat_val * 0.002)) - 25.0);

	return (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r + 0.5);
}

/* Heating time (ms, up to 4032) as register value: 6 bits times 1, 4, 16 or 64 */
static inline uint8_t bme688_gas_wait(unsigned int ms)
{
	unsigned int f = 0;

	while (ms > 63) {
		ms /= 4;
		f++;
	}
	return (uint8_t)(f > 3 ? 0xFF : ms | f << 6);
}

/* g: registers 0x2C, 0x2D. Ohm, 0 = not valid or the plate did not reach its temperature */
static inline uint32_t bme688_gas_ohm(const uint8_t g[2])
{
	int adc = g[0] << 2 | g[1] >> 6;

	if ((g[1] & 0x30) != 0x30) {
		return 0;
	}
	return (uint32_t)(1e6 * (262144u >> (g[1] & 0x0F)) / (4096 + 3 * (adc - 512)));
}

#endif
