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
 *   gas        a7c10005-...  MQ-2: uint16 LE gas_mv (0xFFFF = N/A), uint8 flags
 *              (bit0 alarm, bit1 warmup), uint8 reserved; read+notify, 60 s and on
 *              alarm change (optional, node firmware >= 1.4.0)
 * Link is encrypted (LESC Just Works) before subscribing.
 */
#ifndef LIVING_ROOM_BLE_H_
#define LIVING_ROOM_BLE_H_

#include <stdbool.h>
#include <stddef.h>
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
	bool gas_valid;       /* a gas notification (exactly 4 bytes) arrived on this connection */
	int32_t gas_mv;       /* MQ-2 AO millivolts, -1 = N/A or unknown */
	bool gas_alarm;
	bool gas_warmup;
	int64_t last_rx_ms;   /* k_uptime_get() of the last notification */
	int8_t rssi;          /* dBm the hub receives the node with (link, else last advert), LR_RSSI_NONE = unknown */
	int64_t rssi_ms;      /* k_uptime_get() of that measurement */
};

int lr_ble_start(void);
void lr_ble_get(struct lr_status *out);
/* Called (from the BT RX context, keep it short) on a gas alarm rising edge */
void lr_ble_set_gas_alarm_cb(void (*cb)(void));
/* Reads the RSSI of the live link (HCI Read RSSI) into lr_status.rssi. Blocking:
 * call from a thread, not from a BT callback or the system work queue.
 */
void lr_ble_poll_rssi(void);


/* --- mcumgr SMP client over the node's SMP characteristic (node firmware
 * update relay, web_app/src/node_ota.c). Needs the passkey-authenticated
 * link (CONFIG_APP_NODE_PASSKEY). Call from a thread, never from a BT callback.
 */
/* Link up, authenticated, SMP characteristic found */
bool lr_ble_smp_available(void);
/* Subscribes to the SMP notifications (once per connection) and negotiates the
 * ATT MTU. 0 or a negative errno; *mtu = ATT MTU.
 */
int lr_ble_smp_open(uint16_t *mtu);
/* Sends one SMP request (fragmented to the MTU) and waits for the complete
 * response (header + payload) in rsp. 0, -ETIMEDOUT, -EMSGSIZE, -ENOTCONN, ...
 */
int lr_ble_smp_xfer(const uint8_t *req, size_t len, uint8_t *rsp, size_t rsp_max, size_t *rsp_len,
		    int timeout_ms);
/* Passkey (level 4) pairing on or off. On: re-pairs the node's link and waits
 * up to wait_s seconds until the SMP characteristic is usable; -ETIMEDOUT or
 * -ENOTSUP (no passkey configured). Off: the next connection is Just Works again.
 */
int lr_ble_auth_enable(bool on, int wait_s);
/* Current link parameters (interval in 1.25 ms units, latency, timeout in 10 ms
 * units) and the last result of a parameter update request. -ENOTCONN if down.
 */
int lr_ble_link_info(uint16_t *interval, uint16_t *latency, uint16_t *timeout, int *param_err);
/* Counts connections to the node (changes when the link was re-established) */
uint32_t lr_ble_conn_gen(void);
/* Fast (60-100 ms, no latency) or normal low-power connection parameters */
int lr_ble_set_fast(bool fast);

#endif
