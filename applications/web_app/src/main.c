/*
 * Home Hub - ESP32-C6 sensor node / server.
 *
 * Connects to the home Wi-Fi, serves a dashboard over HTTP and keeps a list
 * of the devices on the LAN. Runs 24/7.
 *
 * All periodic work hangs off one timer, so the CPU wakes once per tick:
 * every 10 s the hub and BME688 readings are taken together (MQTT state
 * goes out every CONFIG_APP_MQTT_STATE_INTERVAL_S, 60 s), and every
 * 60th tick (10 min) a LAN scan is started in the same wake-up. The same
 * tick starts the SNTP clock sync when one is due (wallclock.c).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/net/http/server.h>
#include <zephyr/fatal.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>

#include "app.h"
#include "living_room_ble.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/*
 * The onboard LED on ESP32-C6-DevKitC is a WS2812B RGB LED on GPIO8.
 * It is driven via I2S, not plain GPIO. Use the led_strip API.
 */
#define STRIP_NODE       DT_ALIAS(led_strip)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_NODE, chain_length)

static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
static struct led_rgb pixels[STRIP_NUM_PIXELS];

/* Low brightness: the WS2812 is very bright at full intensity */
static const struct led_rgb status_colors[] = {
	[STATUS_LED_CONNECTING] = { .r = 0x00, .g = 0x00, .b = 0x10 },
	[STATUS_LED_ONLINE]     = { .r = 0x00, .g = 0x08, .b = 0x00 },
	[STATUS_LED_SCANNING]   = { .r = 0x08, .g = 0x00, .b = 0x08 },
};

static K_TIMER_DEFINE(sample_timer, NULL, NULL);

/* Hardware watchdog, fed on every tick: if the sampler stops for 60 s
 * (interrupt stage at 30 s, chip reset 30 s later) the hub restarts.
 */
#define WDT_TIMEOUT_MS 30000
/* Online but nothing published for this long: something is stuck, restart */
#define MQTT_STALL_S   (15 * 60)

static const struct device *const wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int wdt_channel = -1;
static atomic_t next_scan_at;

void status_led_set(enum status_led state)
{
	if (!device_is_ready(strip)) {
		return;
	}
	pixels[0] = status_colors[state];
	led_strip_update_rgb(strip, pixels, STRIP_NUM_PIXELS);
}

/* A crash restarts the hub instead of halting it until someone power-cycles
 * it (Zephyr's default handler halts). The reset cause then reads "software".
 */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	LOG_PANIC();
	LOG_ERR("Fatal error %u, rebooting", reason);
	sys_reboot(SYS_REBOOT_COLD);
	CODE_UNREACHABLE;
}

static void watchdog_start(void)
{
	const struct wdt_timeout_cfg cfg = {
		.window.max = WDT_TIMEOUT_MS,
		.flags = WDT_FLAG_RESET_SOC,
	};

	if (!device_is_ready(wdt)) {
		LOG_WRN("No watchdog");
		return;
	}
	wdt_channel = wdt_install_timeout(wdt, &cfg);
	if (wdt_channel < 0 || wdt_setup(wdt, 0) != 0) {
		LOG_WRN("Watchdog setup failed");
		wdt_channel = -1;
	}
}

/* Wi-Fi up but no state published for MQTT_STALL_S: reboot */
static void check_mqtt_stall(void)
{
	static uint32_t online_since;
	uint32_t now = k_uptime_seconds();

	if (!wifi_is_online()) {
		online_since = 0;
		return;
	}
	if (online_since == 0) {
		online_since = now;
	}
	if (now - MAX(online_since, mqtt_pub_last_ok()) >= MQTT_STALL_S) {
		LOG_ERR("Online but nothing published for %d min, rebooting", MQTT_STALL_S / 60);
		LOG_PANIC();
		sys_reboot(SYS_REBOOT_COLD);
	}
}

uint32_t sampler_next_scan_at(void)
{
	return atomic_get(&next_scan_at);
}

int main(void)
{
	uint32_t tick = 0;
	uint32_t next_scan_tick = 0;
	struct readings r;

	LOG_INF("Home Hub starting");
	ota_log_boot();

	watchdog_start();
	calib_init();
	http_server_start();
	wifi_start();
	lr_ble_set_gas_alarm_cb(mqtt_pub_trigger_now);
	if (lr_ble_start()) {
		LOG_WRN("BLE central not started, living room disabled");
	}

	k_timer_start(&sample_timer, K_NO_WAIT, K_SECONDS(SAMPLE_PERIOD_S));

	for (;; tick++) {
		k_timer_status_sync(&sample_timer);
		if (wdt_channel >= 0) {
			wdt_feed(wdt, wdt_channel);
		}
		check_mqtt_stall();

		wallclock_tick();
		sensors_sample();
		sensors_get(&r);
		history_add(&r);
		mqtt_pub_trigger();

		/* First scan on the first tick after joining Wi-Fi, then every
		 * SCAN_EVERY_TICKS. Manual scans don't move this schedule.
		 */
		if (wifi_is_online() && tick >= next_scan_tick && lan_scan_request()) {
			next_scan_tick = tick + SCAN_EVERY_TICKS;
		}
		atomic_set(&next_scan_at, k_uptime_seconds() +
			   (MAX(next_scan_tick, tick) - tick) * SAMPLE_PERIOD_S);
	}

	return 0;
}
