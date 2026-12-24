/*
 * Home Hub - ESP32-C6 sensor node / server.
 *
 * Connects to the home Wi-Fi, serves a dashboard over HTTP and keeps a list
 * of the devices on the LAN. Runs 24/7.
 *
 * All periodic work hangs off one timer, so the CPU wakes once per tick:
 * every 10 s the hub and BME688 readings are taken together (MQTT state
 * goes out every CONFIG_APP_MQTT_STATE_INTERVAL_S, 60 s), and LAN scans are
 * started in the same wake-up: every CONFIG_APP_SCAN_INTERVAL_MIN while the
 * local page is open, every CONFIG_APP_SCAN_IDLE_INTERVAL_MIN otherwise. The
 * same tick starts the SNTP clock sync when one is due (wallclock.c).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/net/http/server.h>
#include <zephyr/fatal.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>
#include <soc/pcr_reg.h>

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

#if defined(CONFIG_APP_STATUS_LED)
/* Low brightness: the WS2812 is very bright at full intensity */
static const struct led_rgb status_colors[] = {
	[STATUS_LED_CONNECTING] = { .r = 0x00, .g = 0x00, .b = 0x10 },
	[STATUS_LED_ONLINE]     = { .r = 0x00, .g = 0x08, .b = 0x00 },
	[STATUS_LED_SCANNING]   = { .r = 0x08, .g = 0x00, .b = 0x08 },
};
#endif

static K_TIMER_DEFINE(sample_timer, NULL, NULL);

/* Hardware watchdog, fed on every tick: if the sampler stops for 60 s
 * (interrupt stage at 30 s, chip reset 30 s later) the hub restarts.
 */
#define WDT_TIMEOUT_MS 30000
/* See check_mqtt_stall() */
#define MQTT_STALL_S   (15 * 60)
#define NET_STALL_S    (60 * 60)
/* No device-list request for this long: the local page is closed */
#define PAGE_IDLE_S    180

static const struct device *const wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int wdt_channel = -1;
static atomic_t next_scan_at;

#if defined(CONFIG_APP_STATUS_LED)
void status_led_set(enum status_led state)
{
	if (!device_is_ready(strip)) {
		return;
	}
	pixels[0] = status_colors[state];
	led_strip_update_rgb(strip, pixels, STRIP_NUM_PIXELS);
}
#else
void status_led_set(enum status_led state)
{
	ARG_UNUSED(state);
}

/* The WS2812 keeps its last colour as long as it has power, also across an
 * update or reboot: send "off" once, then stop the I2S clock that drives it.
 */
static void status_led_off(void)
{
	const struct device *clk = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_BUS(STRIP_NODE)));

	if (!device_is_ready(strip)) {
		return;
	}
	if (led_strip_update_rgb(strip, pixels, STRIP_NUM_PIXELS) == 0) {
		k_msleep(5);    /* well past the end of the frame */
		(void)clock_control_off(clk, (clock_control_subsys_t)DT_CLOCKS_CELL(
						DT_BUS(STRIP_NODE), offset));
	}
}
#endif

/* Let the CPU clock stop in WFI. The chip's reset default keeps it running
 * while idle; ESP-IDF clears the same bit on the ESP32-C3/S3 but not on the C6.
 * Interrupts and DMA are not affected.
 */
__maybe_unused static void cpu_idle_clock_gate(void)
{
	REG_CLR_BIT(PCR_CPU_WAITI_CONF_REG, PCR_CPU_WAIT_MODE_FORCE_ON);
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

/* Wi-Fi is up but MQTT isn't. A broker that is slow or refuses is no reason to
 * reboot: mqtt_pub.c keeps trying and the 5-minute values wait in flash.
 * Reboot only if the fault may be in the hub:
 *   mqtt-stuck  the MQTT thread hangs, or is connected without publishing
 *   net-stuck   no server reached (TCP+TLS) for an hour; it can't be told from
 *               an internet outage, therefore so late
 */
static void check_mqtt_stall(void)
{
	static uint32_t online_since;
	uint32_t now = k_uptime_seconds();
	uint32_t alive = mqtt_pub_alive_at(), reached = mqtt_pub_reached_at();
	bool conn = mqtt_pub_connected();

	if (!wifi_is_online()) {
		online_since = 0;
		return;
	}
	if (online_since == 0) {
		online_since = now;
	}
	if (now - MIN(MAX(online_since, alive), now) >= MQTT_STALL_S ||
	    (conn && now - MIN(MAX(MAX(online_since, reached), mqtt_pub_last_ok()), now) >= MQTT_STALL_S)) {
		LOG_ERR("MQTT stuck for %d min, rebooting", MQTT_STALL_S / 60);
		hub_reboot("mqtt-stuck");
	}
	if (!conn && now - MIN(MAX(online_since, reached), now) >= NET_STALL_S) {
		LOG_ERR("No broker reached for %d min, rebooting", NET_STALL_S / 60);
		hub_reboot("net-stuck");
	}
}

uint32_t sampler_next_scan_at(void)
{
	return atomic_get(&next_scan_at);
}

/* Uptime of the last device-list request + 1, 0 = never (web_api.c) */
static atomic_t page_seen_s;

void sampler_page_seen(void)
{
	atomic_set(&page_seen_s, k_uptime_seconds() + 1);
}

/* The page reloads the device list every 60 s while it is open */
uint32_t sampler_scan_interval_min(void)
{
	uint32_t seen = atomic_get(&page_seen_s);

	return seen != 0 && k_uptime_seconds() + 1 - seen < PAGE_IDLE_S ?
	       CONFIG_APP_SCAN_INTERVAL_MIN : CONFIG_APP_SCAN_IDLE_INTERVAL_MIN;
}

int main(void)
{
	uint32_t tick = 0;
	uint32_t last_scan_tick = 0;
	bool scanned = false;
	struct readings r;

	LOG_INF("Home Hub starting");
	ota_log_boot();

	watchdog_start();
#if defined(CONFIG_APP_CPU_IDLE_CLOCK_GATE)
	cpu_idle_clock_gate();
#endif
#if !defined(CONFIG_APP_STATUS_LED)
	status_led_off();
#endif
	calib_init();
	wallclock_init();
	history_init();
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
		 * sampler_scan_interval_min(). Opening the page shortens the
		 * interval, so an old list is refreshed on the next tick. Manual
		 * scans don't move this schedule.
		 */
		uint32_t next_scan_tick = scanned ? last_scan_tick +
			SCAN_TICKS(sampler_scan_interval_min()) : 0;

		if (wifi_is_online() && tick >= next_scan_tick && lan_scan_request()) {
			last_scan_tick = tick;
			scanned = true;
			next_scan_tick = tick + SCAN_TICKS(sampler_scan_interval_min());
		}
		atomic_set(&next_scan_at, k_uptime_seconds() +
			   (MAX(next_scan_tick, tick) - tick) * SAMPLE_PERIOD_S);
	}

	return 0;
}
