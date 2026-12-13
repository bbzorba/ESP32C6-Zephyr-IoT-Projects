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

#include "living_room_ble.h"

LOG_MODULE_REGISTER(lr_ble, LOG_LEVEL_INF);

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

static struct bt_conn *conn;
static struct lr_status st = { .rssi = LR_RSSI_NONE };
static struct k_spinlock lock;

static struct bt_gatt_discover_params disc;
static struct bt_gatt_subscribe_params sub_hb, sub_lux, sub_moist;
static struct bt_gatt_discover_params ccc_disc_hb, ccc_disc_lux, ccc_disc_moist;
static int subscribed, subscribe_expected;

static struct k_work scan_work;
static struct k_work_delayable check_work;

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
		p->value_handle = 0;
		return BT_GATT_ITER_STOP;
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

static void on_subscribed(struct bt_conn *c, uint8_t err, struct bt_gatt_subscribe_params *p)
{
	if (err) {
		LOG_WRN("subscribe %u failed (0x%02x)", p->value_handle, err);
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

static uint16_t hb_handle, lux_handle, moist_handle;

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
	subscribe_expected = moist_handle ? 3 : 2;
	if (subscribe(&sub_hb, &ccc_disc_hb, hb_handle) ||
	    subscribe(&sub_lux, &ccc_disc_lux, lux_handle) ||
	    (moist_handle && subscribe(&sub_moist, &ccc_disc_moist, moist_handle))) {
		LOG_WRN("subscribe request failed");
		bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	return BT_GATT_ITER_STOP;
}

static void start_discovery(struct bt_conn *c)
{
	hb_handle = lux_handle = moist_handle = 0;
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
	LOG_INF("Connected, requesting encryption");
	err = bt_conn_set_security(c, BT_SECURITY_L2);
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
	k_spin_unlock(&lock, k);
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
		}
		bt_conn_disconnect(c, BT_HCI_ERR_AUTH_FAIL);
		return;
	}
	LOG_INF("Encrypted (level %u)", level);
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
	bt_conn_auth_info_cb_register(&auth_info);

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable failed (%d)", err);
		return err;
	}
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		settings_load();
	}
	k_work_submit(&scan_work);
	k_work_reschedule(&check_work, LR_CHECK_TICK);
	return 0;
}
