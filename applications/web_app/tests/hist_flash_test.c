/* Host test: gcc -Wall -Wextra -Isrc tests/hist_flash_test.c src/hist_flash.c -o /tmp/hf_test && /tmp/hf_test */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hist_flash.h"

#define SIZE (3 * HF_SECTOR)
static uint8_t mem[SIZE];
static int cut = -1;            /* bytes the next write still gets, -1 = all */
static int erases;

static int rd(uint32_t o, void *b, uint32_t n) { memcpy(b, mem + o, n); return 0; }
static int wr(uint32_t o, const void *b, uint32_t n)
{
	uint32_t m = cut >= 0 ? (uint32_t)cut : n;

	for (uint32_t i = 0; i < m; i++) {
		assert(mem[o + i] == 0xFF);     /* never write a used place */
		mem[o + i] = ((const uint8_t *)b)[i];
	}
	return cut >= 0 ? (cut = -1, -5) : 0;
}
static int er(uint32_t o) { assert(o % HF_SECTOR == 0); memset(mem + o, 0xFF, HF_SECTOR); erases++; return 0; }
static const struct hf_ops ops = { SIZE, rd, wr, er };

static uint32_t first, last, n;
static void cb(const struct hf_rec *r)
{
	if (n++ == 0) {
		first = r->slot;
	} else {
		assert(r->slot >= last);
	}
	last = r->slot;
	assert(r->v[0] == (int16_t)r->slot && r->v[8] == (int16_t)(r->slot + 8) && r->v[9] == (int16_t)(r->slot % 101));
	assert(r->v[10] == INT16_MIN && r->v[11] == (int16_t)(r->slot + 11) && r->st[0] == '1' && r->st[1] == '-');
}
static void cb_old(const struct hf_rec *r)
{
	assert(r->slot == 6000000 && r->v[0] == 1 && r->v[4] == 5 && r->v[9] == INT16_MIN && r->v[10] == 42);
	assert(r->v[11] == INT16_MIN && r->st[0] == '-' && r->st[1] == '1');
	n = 1000;
}
static struct hf_rec mk(uint32_t s)
{
	struct hf_rec r = { .slot = s, .st = { '1', '-' } };

	for (int i = 0; i < HF_SERIES; i++) {
		r.v[i] = i == 10 ? INT16_MIN : i == 9 ? (int16_t)(s % 101) : (int16_t)(s + i);
	}
	return r;
}
static void load(uint32_t f, uint32_t l, uint32_t cnt)
{
	n = 0;
	hf_load(288, cb);
	if (n != cnt || (n && (first != f || last != l))) {
		printf("got %u..%u n %u, want %u..%u n %u\n", first, last, n, f, l, cnt);
		assert(0);
	}
}

int main(void)
{
	struct hf_rec r;
	uint32_t s = 6000000;

	/* rubbish and an erased partition: nothing found, storing works */
	memset(mem, 0xA5, SIZE);
	assert(hf_init(&ops) == 0);
	load(0, 0, 0);
	r = mk(s);
	assert(hf_store(&r) == 0);
	assert(hf_init(&ops) == 1);
	load(s, s, 1);
	memset(mem, 0xFF, SIZE);
	assert(hf_init(&ops) == 0);

	/* every fill level over several rounds incl. the 16-bit wrap: a reboot after each record finds the last ones */
	for (uint32_t i = 0; i < 70000; i++) {
		r = mk(s + i);
		assert(hf_store(&r) == 0);
		if (i < 900 || i > 65000) {
			assert(hf_init(&ops) > 0);
		}
		if (i % 97 == 0 || (i > 65400 && i < 65700)) {
			uint32_t c = i + 1 < 256 ? i + 1 : 0;

			if (c) {
				load(s, s + i, c);
			} else if (i >= 600) {
				n = 0;
				hf_load(200, cb);
				assert(n == 200 && last == s + i);
			}
		}
	}
	s += 70000;
	assert(erases >= 70000 / 128 && erases <= 70000 / 128 + 2);

	/* power cut in the middle of a record: skipped, the next one is stored */
	for (int c = 0; c < HF_REC_LEN; c += 5) {
		r = mk(s++);
		cut = c;
		assert(hf_store(&r) != 0);
		assert(hf_init(&ops) > 0);
		r = mk(s++);
		assert(hf_store(&r) == 0);
		assert(hf_init(&ops) > 0);
		n = 0;
		hf_load(100, cb);
		assert(last == s - 1);
	}

	/* a wrong time in the future doesn't hide the following records */
	r = mk(s + 100000);
	assert(hf_store(&r) == 0);
	r = mk(s);
	assert(hf_store(&r) == 0);
	assert(hf_init(&ops) > 0);
	n = 0;
	hf_load(100, cb);
	assert(last == s);
	/* a record of 1.5.x (11 plain values): read unchanged, without a gas value */
	{
		static const uint8_t old[HF_REC_LEN - 2] = { 0x80, 0x8D, 0x5B, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 0, 0x80, 0, 0x80,
			0, 0x80, 0, 0x80, 0, 0x80, 42, 0, '-', '1', 7, 0 };
		uint16_t c = 0xFFFF;

		memset(mem, 0xFF, SIZE);
		memcpy(mem, old, sizeof(old));
		for (int i = 0; i < 30; i++) {
			c = (uint16_t)(c ^ old[i] << 8);
			for (int k = 0; k < 8; k++) {
				c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1);
			}
		}
		mem[30] = (uint8_t)c;
		mem[31] = (uint8_t)(c >> 8);
		assert(hf_init(&ops) == 1);
		hf_load(288, cb_old);
		assert(n == 1000);
	}
	puts("all hist_flash tests passed");
	return 0;
}
