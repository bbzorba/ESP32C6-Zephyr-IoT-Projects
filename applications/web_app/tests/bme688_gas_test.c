/* Host test: gcc -Wall -Wextra -Isrc tests/bme688_gas_test.c -o /tmp/gas_test -lm && /tmp/gas_test
 * Compares with the integer formulas of Bosch's BME68x driver. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "bme688_gas.h"

static uint32_t bosch_ohm(uint16_t adc, uint8_t range)
{
	uint32_t v1 = UINT32_C(262144) >> range;
	int32_t v2 = (int32_t)adc - 512;

	v2 *= 3;
	v2 = 4096 + v2;
	return UINT32_C(10000) * v1 / (uint32_t)v2 * 100;
}

static int bosch_heat(const struct bme688_gas_cal *c, int t, int amb)
{
	int32_t v1 = amb * c->gh3 / 1000 * 256;
	int32_t v2 = (c->gh1 + 784) * (((c->gh2 + 154009) * t * 5 / 100 + 3276800) / 10);
	int32_t v3 = v1 + v2 / 2, v4 = v3 / (c->res_heat_range + 4), v5 = 131 * c->res_heat_val + 65536;

	return ((v4 / v5 - 250) * 34 + 50) / 100;
}

int main(void)
{
	double worst = 0;
	int off = 0;

	for (int range = 0; range < 16; range++) {
		for (int adc = 0; adc < 1024; adc++) {
			uint8_t g[2] = { (uint8_t)(adc >> 2), (uint8_t)(adc << 6 | 0x30 | range) };
			double a = bme688_gas_ohm(g), b = bosch_ohm((uint16_t)adc, (uint8_t)range);
			double e = abs((int)(a - b)) / b;

			worst = e > worst && b > 5000 ? e : worst;
			g[1] &= 0xEF;
			assert(bme688_gas_ohm(g) == 0);         /* plate too cold */
			g[1] = (uint8_t)((g[1] | 0x10) & 0xDF);
			assert(bme688_gas_ohm(g) == 0);         /* not a gas measurement */
		}
	}
	assert(worst < 0.03);
	srand(1);
	for (int i = 0; i < 100000; i++) {
		struct bme688_gas_cal c = { .gh1 = (int8_t)(rand() % 120 - 80), .gh2 = (int16_t)(rand() % 16000 - 12000),
			.gh3 = (int8_t)(rand() % 40), .res_heat_val = (int8_t)(rand() % 100), .res_heat_range = (uint8_t)(rand() % 3) };
		int d = abs(bme688_res_heat(&c, 320, 25) - bosch_heat(&c, 320, 25));

		off = d > off ? d : off;
	}
	/* the integer version drops the ambient part and rounds down, see the study room node */
	assert(off <= 5);
	assert(bme688_gas_wait(63) == 63 && bme688_gas_wait(150) == (37 | 1 << 6) && bme688_gas_wait(100000) == 0xFF);
	const uint8_t e[4] = { 0x6F, 0xE5, 0xD7, 0x12 }, z[3] = { 0x34, 0, 0x16 };
	struct bme688_gas_cal c = bme688_gas_cal(e, z);

	assert(c.gh1 == -41 && c.gh2 == -6801 && c.gh3 == 18 && c.res_heat_val == 52 && c.res_heat_range == 1);
	assert(bme688_res_heat(&c, 320, 25) == 113);
	printf("ok: gas max difference to Bosch %.2f %%, heater %d steps\n", worst * 100, off);
	return 0;
}
