/*
 * BLE central for the nRF54L15 "living-room-node" (nRF repo,
 * applications/ble_heartbeat). Self-contained so it can be dropped into
 * web_app: call lr_ble_start() once, then poll lr_ble_get().
 *
 * GATT (keep in sync with living_room_svc.h on the nRF side):
 *   service    a7c10001-1b2c-4d3e-8f90-6c6976696e67
 *   heartbeat  a7c10002-...  uint32 LE counter, notify every 5 s
 *   light_lux  a7c10003-...  uint32 LE milli-lux, notify
 *   moisture   a7c10004-...  N x uint8 soil moisture % (255 = no reading), notify
 *              (optional: older node firmware without it still works)
 * Link is encrypted (LESC Just Works) before subscribing.
 */
#ifndef LIVING_ROOM_BLE_H_
#define LIVING_ROOM_BLE_H_

#include <stdbool.h>
#include <stdint.h>

#define LR_UUID_BASE(n) BT_UUID_128_ENCODE(0xa7c10000 | (n), 0x1b2c, 0x4d3e, 0x8f90, 0x6c6976696e67)
#define LR_MOIST_MAX 8
#define LR_MOIST_INVALID 0xFF
#define LR_NODE_NAME "living-room-node"
#define LR_RSSI_NONE 127 /* HCI "RSSI not available" */

struct lr_status {
	bool connected;       /* encrypted link + subscribed */
	bool have_data;       /* at least one heartbeat received since boot */
	uint32_t heartbeat;   /* last counter value */
	uint32_t milli_lux;   /* last lux value (milli-lux) */
	uint8_t moist_n;      /* number of soil sensors reported (0 = none/unsupported) */
	uint8_t moist[LR_MOIST_MAX]; /* percent, LR_MOIST_INVALID = no reading */
	int64_t last_rx_ms;   /* k_uptime_get() of the last notification */
	int8_t rssi;          /* dBm the hub receives the node with (link, else last advert), LR_RSSI_NONE = unknown */
	int64_t rssi_ms;      /* k_uptime_get() of that measurement */
};

int lr_ble_start(void);
void lr_ble_get(struct lr_status *out);
/* Reads the RSSI of the live link (HCI Read RSSI) into lr_status.rssi. Blocking:
 * call from a thread, not from a BT callback or the system work queue.
 */
void lr_ble_poll_rssi(void);

#endif
