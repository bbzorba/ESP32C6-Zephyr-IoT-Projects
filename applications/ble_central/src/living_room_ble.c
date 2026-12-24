/*
 * BLE central: scan -> connect -> encrypt (LESC Just Works, bonded) ->
 * discover -> subscribe heartbeat + light_lux -> log. Any failure or a
 * silent link (no notification for LR_STALE_MS) disconnects, and scanning
 * restarts after the connection object is released.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/settings/settings.h>
#if defined(CONFIG_APP_BLE_TX_PWR_DBM) && CONFIG_APP_BLE_TX_PWR_DBM != 3
#include <esp_bt.h> /* esp_ble_tx_power_set (Espressif controller) */
#endif

#include "living_room_ble.h"

LOG_MODULE_REGISTER(lr_ble, LOG_LEVEL_INF);

/* Node passkey (web_app, wifi.conf). The sensor link stays Just Works (LESC,
 * encrypted, level 2). Only for a node firmware update (web_app/src/node_ota.c)
 * lr_ble_auth_enable() re-pairs with passkey entry (level 4) so the node's
 * mcumgr SMP characteristic may be used, and switches back afterwards.
 * 0/unset: no update relay.
 */
#if defined(CONFIG_APP_NODE_PASSKEY) && CONFIG_APP_NODE_PASSKEY > 0
#define LR_USE_PASSKEY 1
#else
#define LR_USE_PASSKEY 0
#endif
static volatile bool want_auth;
/* Normal link: low-power parameters (the node's own request only covers
 * level 2 links). 400-500 ms interval, no latency, 20 s supervision timeout =
 * 40 chances to keep a weak link. With latency 3 / 8 s (up to 1.4.4, about 4
 * chances) a -85..-95 dBm link dropped every one to two minutes.
 */
#define LR_PARAM_LOW  BT_LE_CONN_PARAM(320, 400, 0, 2000)
/* Firmware update: 60-100 ms, no latency, 10 s supervision timeout. Faster
 * (30 ms / 4 s) did not upload faster (about 1.4 KiB/s either way, limited by
 * the stop-and-wait chunks) but dropped the weak (-90 dBm) link once.
 */
#define LR_PARAM_FAST BT_LE_CONN_PARAM(48, 80, 0, 1000)
#define LR_PARAM_DELAY K_SECONDS(10)

#if defined(CONFIG_APP_NODE_OFFLINE_S)
/* web_app: same rule as living_room.online (Kconfig, default 90 s) */
#define LR_STALE_MS   (CONFIG_APP_NODE_OFFLINE_S * 1000)
#else
#define LR_STALE_MS   20000 /* heartbeat is every 5 s */
#endif
#define LR_CHECK_TICK K_SECONDS(5)

static struct bt_uuid_128 svc_uuid = BT_UUID_INIT_128(LR_UUID_BASE(1));
static struct bt_uuid_128 hb_uuid = BT_UUID_INIT_128(LR_UUID_BASE(2));
static struct bt_uuid_128 lux_uuid = BT_UUID_INIT_128(LR_UUID_BASE(3));
static struct bt_uuid_128 moist_uuid = BT_UUID_INIT_128(LR_UUID_BASE(4));
static struct bt_uuid_128 gas_uuid = BT_UUID_INIT_128(LR_UUID_BASE(5));
/* mcumgr SMP characteristic (BT_UUID_SMP_CHRC) */
static struct bt_uuid_128 smp_uuid =
	BT_UUID_INIT_128(BT_UUID_128_ENCODE(0xda2e7828, 0xfbce, 0x4e01, 0xae9e, 0x261174997c48));

static struct bt_conn *conn;
static struct lr_status st = { .rssi = LR_RSSI_NONE, .gas_mv = -1 };
static struct k_spinlock lock;

static struct bt_gatt_discover_params disc;
static struct bt_gatt_subscribe_params sub_hb, sub_lux, sub_moist, sub_gas;
static struct bt_gatt_discover_params ccc_disc_hb, ccc_disc_lux, ccc_disc_moist, ccc_disc_gas;
static int subscribed, subscribe_expected;
static void (*gas_alarm_cb)(void);

static struct k_work scan_work;
static struct k_work_delayable check_work;
static struct k_work_delayable param_work;
static uint32_t conn_gen;

/* SMP client state (lr_ble_smp_*) */
static uint16_t smp_handle;
static struct bt_gatt_subscribe_params sub_smp;
static struct bt_gatt_discover_params ccc_disc_smp;
static bool smp_subscribed, mtu_done;
static int smp_sub_err;
static K_SEM_DEFINE(smp_sub_sem, 0, 1);
static K_SEM_DEFINE(smp_rx_sem, 0, 1);
static K_SEM_DEFINE(mtu_sem, 0, 1);
static uint8_t *smp_rx_buf;
static size_t smp_rx_max, smp_rx_len;
static bool smp_rx_over;

/* ---------------------------------------------------------------- scan */

struct ad_match {
	bool uuid;
	bool name;
};

static bool ad_parse(struct bt_data *d, void *user)
{
	struct ad_match *m = user;

	switch (d->type) {
	case BT_DATA_UUID128_ALL:
	case BT_DATA_UUID128_SOME:
		for (int i = 0; i + 16 <= d->data_len; i += 16) {
			if (!memcmp(&d->data[i], svc_uuid.val, 16)) {
				m->uuid = true;
			}
		}
		break;
	case BT_DATA_NAME_COMPLETE:
		if (d->data_len == strlen(LR_NODE_NAME) &&
		    !memcmp(d->data, LR_NODE_NAME, d->data_len)) {
			m->name = true;
		}
		break;
	}
	return true;
}

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	struct ad_match m = {0};
	char s[BT_ADDR_LE_STR_LEN];
	int err;

	if (conn || (type != BT_GAP_ADV_TYPE_ADV_IND && type != BT_GAP_ADV_TYPE_SCAN_RSP)) {
		return;
	}
	bt_data_parse(ad, ad_parse, &m);
	if (!m.uuid && !m.name) {
		return;
	}
	if (bt_le_scan_stop()) {
		return;
	}
	{
		k_spinlock_key_t k = k_spin_lock(&lock);

		st.rssi = rssi;
		st.rssi_ms = k_uptime_get();
		k_spin_unlock(&lock, k);
	}
	bt_addr_le_to_str(addr, s, sizeof(s));
	LOG_INF("Found %s (rssi %d), connecting", s, rssi);
	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	if (err) {
		LOG_WRN("create conn failed (%d)", err);
		k_work_submit(&scan_work);
	}
}

static void scan_work_fn(struct k_work *w)
{
	int err;

	if (conn) {
		return;
	}
	err = bt_le_scan_start(BT_LE_SCAN_ACTIVE, device_found);
	if (err && err != -EALREADY) {
		LOG_WRN("scan start failed (%d), retry", err);
		k_work_reschedule(&check_work, K_SECONDS(2));
		return;
	}
	LOG_INF("Scanning for \"%s\"", LR_NODE_NAME);
}

/* ---------------------------------------------------------------- GATT */

static uint8_t on_notify(struct bt_conn *c, struct bt_gatt_subscribe_params *p,
			 const void *data, uint16_t len)
{
	if (!data) {
		LOG_INF("subscription %u removed", p->value_handle);
		if (p == &sub_smp) {
			smp_subscribed = false;
		}
		p->value_handle = 0;
		return BT_GATT_ITER_STOP;
	}
	if (p == &sub_smp) {
		/* One SMP response, possibly in several notifications: header
		 * (8 bytes, big-endian length at [2]) + payload.
		 */
		k_spinlock_key_t k = k_spin_lock(&lock);
		bool done = false;

		if (smp_rx_buf) {
			if (smp_rx_len + len > smp_rx_max) {
				smp_rx_over = true;
				done = true;
			} else {
				memcpy(smp_rx_buf + smp_rx_len, data, len);
				smp_rx_len += len;
				done = smp_rx_len >= 8 &&
				       smp_rx_len >= 8 + (size_t)sys_get_be16(smp_rx_buf + 2);
			}
		}
		k_spin_unlock(&lock, k);
		if (done) {
			k_sem_give(&smp_rx_sem);
		}
		return BT_GATT_ITER_CONTINUE;
	}
	if (p == &sub_gas) {
		/* exactly 4 bytes: u16 LE gas_mv (0xFFFF = N/A), flags, reserved */
		if (len != 4) {
			return BT_GATT_ITER_CONTINUE;
		}
		const uint8_t *g = data;
		uint16_t mv = sys_get_le16(g);
		bool alarm = g[2] & 0x01, warm = g[2] & 0x02, rising;
		k_spinlock_key_t k = k_spin_lock(&lock);

		rising = alarm && !(st.gas_valid && st.gas_alarm);
		st.gas_valid = true;
		st.gas_mv = mv == 0xFFFF ? -1 : mv;
		st.gas_alarm = alarm;
		st.gas_warmup = warm;
		st.last_rx_ms = k_uptime_get();
		k_spin_unlock(&lock, k);
		LOG_INF("gas %d mV%s%s", mv == 0xFFFF ? -1 : (int)mv, alarm ? " ALARM" : "",
			warm ? " warmup" : "");
		if (rising) {
			LOG_WRN("Gas alarm (MQ-2 %d mV)", mv == 0xFFFF ? -1 : (int)mv);
			if (gas_alarm_cb) {
				gas_alarm_cb();
			}
		}
		return BT_GATT_ITER_CONTINUE;
	}
	if (p == &sub_moist) {
		/* 1..LR_MOIST_MAX bytes, each 0..100 % or 255 (no reading). */
		if (len < 1 || len > LR_MOIST_MAX) {
			return BT_GATT_ITER_CONTINUE;
		}
		const uint8_t *m = data;
		k_spinlock_key_t k = k_spin_lock(&lock);

		st.moist_n = len;
		for (int i = 0; i < len; i++) {
			st.moist[i] = (m[i] <= 100) ? m[i] : LR_MOIST_INVALID;
		}
		st.last_rx_ms = k_uptime_get();
		k_spin_unlock(&lock, k);
		LOG_INF("soil moisture x%u, first %u %%", (unsigned int)len, m[0]);
		return BT_GATT_ITER_CONTINUE;
	}
	if (len < 4) {
		return BT_GATT_ITER_CONTINUE;
	}
	uint32_t v = sys_get_le32(data);
	k_spinlock_key_t k = k_spin_lock(&lock);

	if (p == &sub_hb) {
		st.heartbeat = v;
		st.have_data = true;
	} else {
		st.milli_lux = v;
	}
	st.last_rx_ms = k_uptime_get();
	k_spin_unlock(&lock, k);

	if (p == &sub_hb) {
		LOG_INF("heartbeat %u", v);
	} else {
		LOG_INF("light %u.%03u lx", v / 1000, v % 1000);
	}
	return BT_GATT_ITER_CONTINUE;
}

static int subscribe_next(void);

static void on_subscribed(struct bt_conn *c, uint8_t err, struct bt_gatt_subscribe_params *p)
{
	if (err) {
		LOG_WRN("subscribe %u failed (0x%02x)", p->value_handle, err);
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}
	if (subscribe_next() < 0) {
		LOG_WRN("subscribe request failed");
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}
	if (++subscribed == subscribe_expected) {
		k_spinlock_key_t k = k_spin_lock(&lock);

		st.connected = true;
		st.last_rx_ms = k_uptime_get();
		k_spin_unlock(&lock, k);
		LOG_INF("Subscribed to %d characteristics", subscribed);
	}
}

static int subscribe(struct bt_gatt_subscribe_params *p, struct bt_gatt_discover_params *d,
		     uint16_t value_handle)
{
	memset(p, 0, sizeof(*p));
	p->notify = on_notify;
	p->subscribe = on_subscribed;
	p->value = BT_GATT_CCC_NOTIFY;
	p->value_handle = value_handle;
	p->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
	p->end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	p->disc_params = d;
	/* Drop the subscription on disconnect; re-subscribed on every connect. */
	atomic_set_bit(p->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
	return bt_gatt_subscribe(conn, p);
}

static uint16_t hb_handle, lux_handle, moist_handle, gas_handle;
static uint8_t sub_step;

/* Starts the next pending subscription: 1 started, 0 none left, <0 error. */
static int subscribe_next(void)
{
	while (sub_step < 4) {
		int step = sub_step++;
		int err = 0;

		if (step == 0) {
			err = subscribe(&sub_hb, &ccc_disc_hb, hb_handle);
		} else if (step == 1) {
			err = subscribe(&sub_lux, &ccc_disc_lux, lux_handle);
		} else if (step == 2 && moist_handle) {
			err = subscribe(&sub_moist, &ccc_disc_moist, moist_handle);
		} else if (step == 3 && gas_handle) {
			err = subscribe(&sub_gas, &ccc_disc_gas, gas_handle);
		} else {
			continue;
		}
		return err ? err : 1;
	}
	return 0;
}

static uint8_t on_discover(struct bt_conn *c, const struct bt_gatt_attr *attr,
			   struct bt_gatt_discover_params *p)
{
	if (attr) {
		const struct bt_gatt_chrc *chrc = attr->user_data;

		if (!bt_uuid_cmp(chrc->uuid, &hb_uuid.uuid)) {
			hb_handle = chrc->value_handle;
		} else if (!bt_uuid_cmp(chrc->uuid, &lux_uuid.uuid)) {
			lux_handle = chrc->value_handle;
		} else if (!bt_uuid_cmp(chrc->uuid, &moist_uuid.uuid)) {
			moist_handle = chrc->value_handle;
		} else if (!bt_uuid_cmp(chrc->uuid, &gas_uuid.uuid)) {
			gas_handle = chrc->value_handle;
		} else if (!bt_uuid_cmp(chrc->uuid, &smp_uuid.uuid)) {
			smp_handle = chrc->value_handle;
		}
		return BT_GATT_ITER_CONTINUE;
	}

	/* Discovery finished */
	if (!hb_handle || !lux_handle) {
		LOG_WRN("living-room characteristics not found");
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return BT_GATT_ITER_STOP;
	}
	subscribed = 0;
	subscribe_expected = 2 + (moist_handle ? 1 : 0) + (gas_handle ? 1 : 0);
	if (!gas_handle) {
		LOG_INF("No gas characteristic (node firmware < 1.4.0), continuing without");
	}
	/* One at a time: every auto-discovered subscription holds an ATT request
	 * (default 3 L2CAP TX buffers), a 4th at once fails with -ENOMEM.
	 */
	sub_step = 0;
	if (subscribe_next() < 0) {
		LOG_WRN("subscribe request failed");
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	return BT_GATT_ITER_STOP;
}

static void start_discovery(struct bt_conn *c)
{
	hb_handle = lux_handle = moist_handle = gas_handle = 0;
	smp_handle = 0;
	memset(&disc, 0, sizeof(disc));
	disc.func = on_discover;
	disc.type = BT_GATT_DISCOVER_CHARACTERISTIC;
	disc.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	disc.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	if (bt_gatt_discover(c, &disc)) {
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

/* ---------------------------------------------------------------- conn */

static void connected(struct bt_conn *c, uint8_t err)
{
	if (c != conn) {
		return;
	}
	if (err) {
		LOG_WRN("connect failed (0x%02x)", err);
		bt_conn_unref(conn);
		conn = NULL;
		k_work_submit(&scan_work);
		return;
	}
	conn_gen++;
	LOG_INF("Connected, requesting encryption");
	err = bt_conn_set_security(c, want_auth ? BT_SECURITY_L4 : BT_SECURITY_L2);
	if (err) {
		LOG_WRN("set_security failed (%d)", err);
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void disconnected(struct bt_conn *c, uint8_t reason)
{
	if (c != conn) {
		return;
	}
	LOG_INF("Disconnected (0x%02x)", reason);
	k_spinlock_key_t k = k_spin_lock(&lock);

	st.connected = false;
	st.gas_valid = false; /* stale until the next notification */
	st.gas_mv = -1;
	st.gas_alarm = st.gas_warmup = false;
	smp_subscribed = false;
	mtu_done = false;
	smp_handle = 0;
	k_spin_unlock(&lock, k);
	k_work_cancel_delayable(&param_work);
	bt_conn_unref(conn);
	conn = NULL;
}

static void recycled(void)
{
	k_work_submit(&scan_work);
}

static void security_changed(struct bt_conn *c, bt_security_t level, enum bt_security_err err)
{
	if (c != conn) {
		return;
	}
	if (err) {
		LOG_WRN("security failed (level %u, err %d)", level, err);
		if (err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING) {
			/* Peer lost its bond (e.g. reflashed): forget ours, re-pair. */
			bt_unpair(BT_ID_DEFAULT, bt_conn_get_dst(c));
		} else if (LR_USE_PASSKEY && !want_auth) {
			/* The node refuses Just Works: it holds an authenticated bond
			 * for the hub (made for a firmware update). Use the passkey
			 * from now on (until the hub reboots).
			 */
			LOG_WRN("Node wants an authenticated link, using the passkey");
			lr_ble_auth_enable(true, 0);
		}
		bt_conn_disconnect(c, BT_HCI_ERR_AUTH_FAIL);
		return;
	}
	LOG_INF("Encrypted (level %u)", level);
	/* Low-power link parameters once the first GATT discovery is done */
	k_work_reschedule(&param_work, LR_PARAM_DELAY);
	start_discovery(c);
}

BT_CONN_CB_DEFINE(lr_conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
	.security_changed = security_changed,
};

static void pairing_complete(struct bt_conn *c, bool bonded)
{
	LOG_INF("Paired, bonded=%d", bonded);
}

static void pairing_failed(struct bt_conn *c, enum bt_security_err reason)
{
	LOG_WRN("Pairing failed (%d)", reason);
}

static struct bt_conn_auth_info_cb auth_info = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
};

#if LR_USE_PASSKEY
/* The node displays nothing the hub could read: the passkey is shared out of
 * band (build-time config, never logged).
 */
static void auth_passkey_entry(struct bt_conn *c)
{
	bt_conn_auth_passkey_entry(c, CONFIG_APP_NODE_PASSKEY);
}

static void auth_cancel(struct bt_conn *c)
{
	LOG_WRN("Pairing cancelled");
}

static struct bt_conn_auth_cb auth_cb = {
	.passkey_entry = auth_passkey_entry,
	.cancel = auth_cancel,
};
#endif

static int last_param_err;

uint32_t lr_ble_conn_gen(void)
{
	return conn_gen;
}
static volatile bool fast_mode;

int lr_ble_link_info(uint16_t *interval, uint16_t *latency, uint16_t *timeout, int *param_err)
{
	struct bt_conn_info info;

	*param_err = last_param_err;
	if (!conn || bt_conn_get_info(conn, &info) || info.type != BT_CONN_TYPE_LE) {
		return -ENOTCONN;
	}
	*interval = info.le.interval;
	*latency = info.le.latency;
	*timeout = info.le.timeout;
	return 0;
}

/* Runs LR_PARAM_DELAY after encryption and again until the link really uses
 * the low-power parameters: on a weak link the subscriptions can take longer
 * than the delay, and an update can fail. The link then stayed at the 50 ms
 * discovery interval with its short 4 s supervision timeout for good.
 */
static void param_fn(struct k_work *w)
{
	struct bt_conn_info info;
	int err;

	if (!conn || fast_mode) {
		/* A new connection starts this again after its encryption. During a
		 * node update the link stays fast, also over a reconnect, until
		 * lr_ble_set_fast(false) starts this again.
		 */
		return;
	}
	if (st.connected) {
		if (bt_conn_get_info(conn, &info) == 0 && info.type == BT_CONN_TYPE_LE &&
		    info.le.interval >= LR_PARAM_LOW->interval_min &&
		    info.le.latency == LR_PARAM_LOW->latency &&
		    info.le.timeout == LR_PARAM_LOW->timeout) {
			return;
		}
		err = bt_conn_le_param_update(conn, LR_PARAM_LOW);
		last_param_err = err;
		if (err && err != -EALREADY) {
			LOG_WRN("low-power conn params failed (%d)", err);
		}
	}
	k_work_reschedule(&param_work, LR_PARAM_DELAY);
}

/* ---------------------------------------------------------------- SMP */

static void on_smp_subscribed(struct bt_conn *c, uint8_t err, struct bt_gatt_subscribe_params *p)
{
	smp_sub_err = err;
	k_sem_give(&smp_sub_sem);
}

static void on_mtu(struct bt_conn *c, uint8_t err, struct bt_gatt_exchange_params *p)
{
	k_sem_give(&mtu_sem);
}

bool lr_ble_smp_available(void)
{
	return LR_USE_PASSKEY && st.connected && smp_handle != 0 && conn &&
	       bt_conn_get_security(conn) >= BT_SECURITY_L3;
}

int lr_ble_smp_open(uint16_t *mtu)
{
	static struct bt_gatt_exchange_params mtu_params;
	struct bt_conn *c;
	int err = 0;

	if (!lr_ble_smp_available()) {
		return -ENOTCONN;
	}
	c = bt_conn_ref(conn);
	if (!c) {
		return -ENOTCONN;
	}
	if (!mtu_done) {
		mtu_params.func = on_mtu;
		k_sem_reset(&mtu_sem);
		err = bt_gatt_exchange_mtu(c, &mtu_params);
		if (err == 0) {
			k_sem_take(&mtu_sem, K_SECONDS(10));
		}
		mtu_done = true; /* -EALREADY etc.: the MTU is what it is */
		err = 0;
	}
	if (!smp_subscribed) {
		memset(&sub_smp, 0, sizeof(sub_smp));
		sub_smp.notify = on_notify;
		sub_smp.subscribe = on_smp_subscribed;
		sub_smp.value = BT_GATT_CCC_NOTIFY;
		sub_smp.value_handle = smp_handle;
		sub_smp.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
		sub_smp.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
		sub_smp.disc_params = &ccc_disc_smp;
		atomic_set_bit(sub_smp.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
		k_sem_reset(&smp_sub_sem);
		smp_sub_err = -ETIMEDOUT;
		err = bt_gatt_subscribe(c, &sub_smp);
		if (err == 0) {
			k_sem_take(&smp_sub_sem, K_SECONDS(10));
			err = smp_sub_err;
		}
		if (err == 0) {
			smp_subscribed = true;
		}
	}
	if (err == 0 && mtu) {
		*mtu = bt_gatt_get_mtu(c);
	}
	bt_conn_unref(c);
	return err;
}

int lr_ble_smp_xfer(const uint8_t *req, size_t len, uint8_t *rsp, size_t rsp_max, size_t *rsp_len,
		    int timeout_ms)
{
	struct bt_conn *c;
	size_t chunk, off = 0;
	int err = 0;

	if (!smp_subscribed || !conn) {
		return -ENOTCONN;
	}
	c = bt_conn_ref(conn);
	if (!c) {
		return -ENOTCONN;
	}
	chunk = bt_gatt_get_mtu(c) - 3;
	k_sem_reset(&smp_rx_sem);
	k_spinlock_key_t k = k_spin_lock(&lock);

	smp_rx_buf = rsp;
	smp_rx_max = rsp_max;
	smp_rx_len = 0;
	smp_rx_over = false;
	k_spin_unlock(&lock, k);

	while (off < len && err == 0) {
		size_t n = MIN(chunk, len - off);

		err = bt_gatt_write_without_response(c, smp_handle, req + off, n, false);
		off += n;
	}
	if (err == 0 && k_sem_take(&smp_rx_sem, K_MSEC(timeout_ms)) != 0) {
		err = -ETIMEDOUT;
	}
	k = k_spin_lock(&lock);
	smp_rx_buf = NULL;
	if (err == 0) {
		*rsp_len = smp_rx_len;
		err = smp_rx_over ? -EMSGSIZE : 0;
	}
	k_spin_unlock(&lock, k);
	bt_conn_unref(c);
	return err;
}

int lr_ble_auth_enable(bool on, int wait_s)
{
#if LR_USE_PASSKEY
	if (!on) {
		/* Stays on: the node keeps an authenticated bond for the hub, which
		 * a Just Works pairing could not replace. Reset by a hub reboot.
		 */
		return 0;
	}
	if (lr_ble_smp_available()) {
		want_auth = true;
		return 0;
	}
	int err = bt_conn_auth_cb_register(&auth_cb);

	if (err && err != -EALREADY) {
		return err;
	}
	bool was = want_auth;

	want_auth = true;
	if (wait_s == 0) {
		return 0; /* escalation after a refused Just Works pairing: the retry follows */
	}
	if (conn && !was) {
		/* forget the Just Works bond and drop the link: it comes back
		 * through scan -> connect -> passkey pairing
		 */
		bt_addr_le_t addr = *bt_conn_get_dst(conn);

		LOG_INF("Re-pairing the node with passkey for a firmware update");
		bt_unpair(BT_ID_DEFAULT, &addr);
	}
	for (int i = 0; i < wait_s * 2; i++) {
		k_sleep(K_MSEC(500));
		if (lr_ble_smp_available()) {
			return 0;
		}
	}
	return -ETIMEDOUT;
#else
	return on ? -ENOTSUP : 0;
#endif
}

int lr_ble_set_fast(bool fast)
{
	fast_mode = fast;
	if (!conn || !st.connected) {
		return -ENOTCONN;
	}
	fast_mode = fast;
	int err = bt_conn_le_param_update(conn, fast ? LR_PARAM_FAST : LR_PARAM_LOW);

	last_param_err = err;
	if (!fast) {
		k_work_reschedule(&param_work, LR_PARAM_DELAY); /* check that it took effect */
	}
	return err == -EALREADY ? 0 : err;
}

/* Watchdog for silent links + retry for failed scan starts. */
static void check_fn(struct k_work *w)
{
	k_spinlock_key_t k = k_spin_lock(&lock);
	bool stale = st.connected && (k_uptime_get() - st.last_rx_ms > LR_STALE_MS);

	k_spin_unlock(&lock, k);
	if (stale && conn) {
		LOG_WRN("No data for %d s, dropping link", (int)(LR_STALE_MS / 1000));
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	if (!conn) {
		k_work_submit(&scan_work);
	}
	k_work_reschedule(&check_work, LR_CHECK_TICK);
}

void lr_ble_get(struct lr_status *out)
{
	k_spinlock_key_t k = k_spin_lock(&lock);

	*out = st;
	k_spin_unlock(&lock, k);
}

void lr_ble_set_gas_alarm_cb(void (*cb)(void))
{
	gas_alarm_cb = cb;
}

void lr_ble_poll_rssi(void)
{
	struct bt_hci_cp_read_rssi *cp;
	struct bt_hci_rp_read_rssi *rp;
	struct net_buf *buf, *rsp = NULL;
	struct bt_conn *c;
	uint16_t handle;
	k_spinlock_key_t k = k_spin_lock(&lock);
	bool up = st.connected;

	k_spin_unlock(&lock, k);
	c = (up && conn) ? bt_conn_ref(conn) : NULL; /* NULL if it is being released */
	if (!c) {
		return;
	}
	if (bt_hci_get_conn_handle(c, &handle) == 0 &&
	    (buf = bt_hci_cmd_alloc(K_MSEC(100))) != NULL) {
		cp = net_buf_add(buf, sizeof(*cp));
		cp->handle = sys_cpu_to_le16(handle);
		if (bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp) == 0) {
			rp = (void *)rsp->data;
			if (rp->status == 0 && rp->rssi != LR_RSSI_NONE) {
				k = k_spin_lock(&lock);
				st.rssi = rp->rssi;
				st.rssi_ms = k_uptime_get();
				k_spin_unlock(&lock, k);
			}
			net_buf_unref(rsp);
		}
	}
	bt_conn_unref(c);
}

int lr_ble_start(void)
{
	int err;

	k_work_init(&scan_work, scan_work_fn);
	k_work_init_delayable(&check_work, check_fn);
	k_work_init_delayable(&param_work, param_fn);
	bt_conn_auth_info_cb_register(&auth_info);

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable failed (%d)", err);
		return err;
	}
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		settings_load();
	}
#if defined(CONFIG_APP_BLE_TX_PWR_DBM) && CONFIG_APP_BLE_TX_PWR_DBM != 3
	{
		/* esp_power_level_t index: 0 dBm = 8, then +3 dBm per step */
		esp_power_level_t lvl = ESP_PWR_LVL_N0 + CONFIG_APP_BLE_TX_PWR_DBM / 3;
		esp_err_t e1 = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, lvl);
		esp_err_t e2 = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_SCAN, lvl);
		esp_err_t e3 = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_CONN_HDL0, lvl);

		LOG_INF("BLE TX power %d dBm (%d %d %d)", CONFIG_APP_BLE_TX_PWR_DBM, e1, e2, e3);
	}
#endif
	k_work_submit(&scan_work);
	k_work_reschedule(&check_work, LR_CHECK_TICK);
	return 0;
}
