/*
 * Wall-clock time for the "ts" field of the MQTT state message.
 *
 * The hub has no RTC, so Unix time comes from SNTP and is kept as an
 * offset to the uptime clock. The sampler tick calls wallclock_tick(); it
 * starts a sync on the first tick after Wi-Fi comes up, then every
 * RESYNC_S, and every RETRY_S while syncs fail. No timer of its own, so the
 * hub still wakes only on the sampler tick.
 *
 * Until the first sync wallclock_unix() returns 0 and the publisher leaves
 * "ts" out; the live page then stamps readings with their arrival time.
 *
 * The query runs on the system work queue and blocks it for at most the
 * DNS lookup plus SNTP_TIMEOUT_MS.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/sntp.h>

#include "app.h"

LOG_MODULE_REGISTER(wallclock, LOG_LEVEL_INF);

#define SNTP_TIMEOUT_MS 3000
#define RESYNC_S        (6 * 3600)
#define RETRY_S         60
/* Anything earlier is not a real clock (the live page also checks) */
#define MIN_VALID_UNIX  1700000000ULL

static struct k_spinlock lock;
static int64_t offset_ms;       /* Unix ms minus uptime ms; 0 = never synced */
static atomic_t next_sync_at;   /* uptime seconds of the next sync, 0 = now */

static void sync_work_handler(struct k_work *work)
{
	struct sntp_time t;
	int64_t before, after, unix_ms;
	int ret;

	ARG_UNUSED(work);

	before = k_uptime_get();
	ret = sntp_simple(CONFIG_APP_SNTP_SERVER, SNTP_TIMEOUT_MS, &t);
	after = k_uptime_get();
	if (ret < 0 || t.seconds < MIN_VALID_UNIX) {
		/* next_sync_at already points RETRY_S ahead */
		LOG_WRN("SNTP sync with %s failed (%d)", CONFIG_APP_SNTP_SERVER, ret);
		return;
	}

	unix_ms = (int64_t)t.seconds * 1000 + (int64_t)(((uint64_t)t.fraction * 1000) >> 32);
	K_SPINLOCK(&lock) {
		/* The reply was sent between before and after: take the middle */
		offset_ms = unix_ms - (before + after) / 2;
	}
	atomic_set(&next_sync_at, k_uptime_seconds() + RESYNC_S);
	LOG_INF("Clock synced with %s: %u (Unix s)", CONFIG_APP_SNTP_SERVER,
		(unsigned int)t.seconds);
}

static K_WORK_DEFINE(sync_work, sync_work_handler);

/* The time of the last tick, in LP RAM across a reset (not a power cut): after
 * the recovery reboot in a long Wi-Fi outage there is no SNTP, but the readings
 * still need a time for the history. A few seconds off until the next sync.
 */
#define KEEP_MAGIC 0x434c4b31u
#define BOOT_MS    2000         /* reset and MCUboot, before the uptime starts */
static struct { uint32_t magic, unix_s, inv; } keep __attribute__((section(".rtc_noinit.clock")));

void wallclock_keep(void)
{
	uint32_t t = wallclock_unix(k_uptime_seconds());

	if (t != 0) {
		keep.magic = KEEP_MAGIC;
		keep.unix_s = t;
		keep.inv = ~t;
	}
}

void wallclock_init(void)
{
	if (strcmp(ota_reset_cause(), "power-on") != 0 && keep.magic == KEEP_MAGIC &&
	    keep.inv == ~keep.unix_s && keep.unix_s >= MIN_VALID_UNIX) {
		K_SPINLOCK(&lock) {
			offset_ms = (int64_t)keep.unix_s * 1000 + BOOT_MS;
		}
	}
	keep.magic = 0;
}

void wallclock_tick(void)
{
	uint32_t now = k_uptime_seconds();

	wallclock_keep();
	if (!wifi_is_online() || now < (uint32_t)atomic_get(&next_sync_at)) {
		return;
	}
	/* Retry time unless the sync succeeds; also stops repeat submits */
	atomic_set(&next_sync_at, now + RETRY_S);
	k_work_submit(&sync_work);
}

uint32_t wallclock_unix(uint32_t uptime_s)
{
	int64_t off;

	K_SPINLOCK(&lock) {
		off = offset_ms;
	}
	if (off == 0) {
		return 0;
	}
	return (uint32_t)((off + (int64_t)uptime_s * 1000) / 1000);
}
