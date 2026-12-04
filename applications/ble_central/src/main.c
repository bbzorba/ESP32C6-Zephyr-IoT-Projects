/*
 * ESP32-C6 BLE central demo: connects to the nRF54L15 "living-room-node"
 * (see living_room_ble.h) and prints its state every 10 s.
 * Standalone test app - not the hub firmware (applications/web_app).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "living_room_ble.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
	struct lr_status s;

	if (lr_ble_start()) {
		return 0;
	}
	for (;;) {
		k_sleep(K_SECONDS(10));
		lr_ble_get(&s);
		LOG_INF("living_room: online=%d hb=%u lux=%u.%03u age=%lld ms", s.connected,
			s.heartbeat, s.milli_lux / 1000, s.milli_lux % 1000,
			s.have_data ? k_uptime_get() - s.last_rx_ms : -1LL);
	}
}
