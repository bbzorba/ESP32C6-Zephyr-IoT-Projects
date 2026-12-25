/*
 * One 32-byte record per slot: slot (4), values 0..10 (22), states (2), sequence
 * number (2), CRC-16 (2), little endian. Since 1.6.0 (mark: bit 7 of the first
 * state) value 11 lies in the upper bytes of values 9 and 10, which only need
 * 0..100 or none (0xFF). The records fill the partition as a
 * ring; the first record of a sector erases that sector. At 288 records a day
 * a 32 KB partition (1024 records) erases each sector every 3.5 days, about
 * 100 times a year (flash: 100 000 cycles).
 *
 * The end of the ring is the record with the newest sequence number, not the
 * newest time, so one wrong time can't move it.
 */

#include "hist_flash.h"

#include <string.h>

#define NONE   INT16_MIN
#define V11    0x80            /* mark in the first state */
#define PER_SECTOR (HF_SECTOR / HF_REC_LEN)

static const struct hf_ops *ops;
static uint32_t next;           /* record to write next */
static uint32_t last_slot;      /* slot of the newest record */
static uint16_t seq;            /* sequence number of the next record */
static bool empty;

static uint32_t records(void)
{
	return ops->size / HF_REC_LEN;
}

static uint16_t crc16(const uint8_t *d, uint32_t n)
{
	uint16_t c = 0xFFFF;

	while (n--) {
		c ^= (uint16_t)(*d++ << 8);
		for (int i = 0; i < 8; i++) {
			c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1);
		}
	}
	return c;
}

static void put16(uint8_t *b, uint16_t v)
{
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
}

static uint16_t get16(const uint8_t *b)
{
	return (uint16_t)(b[0] | b[1] << 8);
}

static bool blank(uint32_t r)
{
	uint8_t b[HF_REC_LEN];

	if (ops->read(r * HF_REC_LEN, b, sizeof(b)) != 0) {
		return false;
	}
	for (int i = 0; i < HF_REC_LEN; i++) {
		if (b[i] != 0xFF) {
			return false;
		}
	}
	return true;
}

/* false: blank, torn or not ours */
static bool get(uint32_t r, struct hf_rec *rec, uint16_t *s)
{
	uint8_t b[HF_REC_LEN];

	if (ops->read(r * HF_REC_LEN, b, sizeof(b)) != 0 || crc16(b, 30) != get16(b + 30)) {
		return false;
	}
	rec->slot = get16(b) | (uint32_t)get16(b + 2) << 16;
	for (int i = 0; i < 11; i++) {
		rec->v[i] = (int16_t)get16(b + 4 + 2 * i);
	}
	rec->v[11] = NONE;
	if (b[26] & V11) {
		rec->v[9] = b[22] == 0xFF ? NONE : b[22];
		rec->v[10] = b[24] == 0xFF ? NONE : b[24];
		rec->v[11] = (int16_t)(b[23] | b[25] << 8);
	}
	rec->st[0] = (char)(b[26] & ~V11);
	rec->st[1] = (char)b[27];
	*s = get16(b + 28);
	return true;
}

int hf_init(const struct hf_ops *o)
{
	struct hf_rec rec;
	uint16_t s;
	int found = 0;

	ops = o;
	next = 0;
	seq = 0;
	empty = true;
	for (uint32_t r = 0; r < records(); r++) {
		if (!get(r, &rec, &s)) {
			continue;
		}
		found++;
		/* the ring is far shorter than 32768: signed distance = age */
		if (empty || (int16_t)(s - seq) >= 0) {
			empty = false;
			seq = (uint16_t)(s + 1);
			next = (r + 1) % records();
			last_slot = rec.slot;
		}
	}
	return found;
}

void hf_load(uint32_t max_age, void (*cb)(const struct hf_rec *rec))
{
	struct hf_rec rec;
	uint16_t s;

	for (uint32_t i = 0; !empty && i < records(); i++) {
		if (get((next + i) % records(), &rec, &s) && rec.slot <= last_slot &&
		    last_slot - rec.slot < max_age) {
			cb(&rec);
		}
	}
}

int hf_store(const struct hf_rec *rec)
{
	uint8_t b[HF_REC_LEN];
	int ret;

	/* skip places left half written by a power cut */
	while (next % PER_SECTOR != 0 && !blank(next)) {
		next = (next + 1) % records();
	}
	if (next % PER_SECTOR == 0) {
		ret = ops->erase(next * HF_REC_LEN);
		if (ret != 0) {
			return ret;
		}
	}
	put16(b, (uint16_t)rec->slot);
	put16(b + 2, (uint16_t)(rec->slot >> 16));
	for (int i = 0; i < 9; i++) {
		put16(b + 4 + 2 * i, (uint16_t)rec->v[i]);
	}
	b[22] = rec->v[9] >= 0 && rec->v[9] < 0xFF ? (uint8_t)rec->v[9] : 0xFF;
	b[23] = (uint8_t)rec->v[11];
	b[24] = rec->v[10] >= 0 && rec->v[10] < 0xFF ? (uint8_t)rec->v[10] : 0xFF;
	b[25] = (uint8_t)((uint16_t)rec->v[11] >> 8);
	b[26] = (uint8_t)rec->st[0] | V11;
	b[27] = (uint8_t)rec->st[1];
	put16(b + 28, seq);
	put16(b + 30, crc16(b, 30));
	ret = ops->write(next * HF_REC_LEN, b, sizeof(b));
	next = (next + 1) % records();
	if (ret == 0) {
		seq++;
		last_slot = rec->slot;
		empty = false;
	}
	return ret;
}
