/*
 * Ring of finished 5-minute history slots in flash (hist_flash.c), so a
 * reboot or power cut doesn't lose what was measured while offline.
 * No Zephyr dependency: tests/hist_flash_test.c runs it on the PC.
 */
#ifndef HIST_FLASH_H_
#define HIST_FLASH_H_

#include <stdbool.h>
#include <stdint.h>

#define HF_SERIES   12          /* v[5]..v[10]: soil moisture 0..100 %, v[11]: gas */
#define HF_STATES   2
#define HF_REC_LEN  32          /* a multiple of the flash write block */
#define HF_SECTOR   4096

struct hf_rec {
	uint32_t slot;          /* Unix s / 300 */
	int16_t v[HF_SERIES];
	char st[HF_STATES];
};

struct hf_ops {
	uint32_t size;          /* bytes, whole sectors, at least 2 */
	int (*read)(uint32_t off, void *buf, uint32_t len);
	int (*write)(uint32_t off, const void *buf, uint32_t len);
	int (*erase)(uint32_t off);     /* one sector */
};

/* Finds the end of the ring. Returns the number of valid records. */
int hf_init(const struct hf_ops *ops);
/* Oldest valid record first, only those less than max_age slots older than
 * the newest one. A later record of the same slot comes later.
 */
void hf_load(uint32_t max_age, void (*cb)(const struct hf_rec *rec));
int hf_store(const struct hf_rec *rec);

#endif
