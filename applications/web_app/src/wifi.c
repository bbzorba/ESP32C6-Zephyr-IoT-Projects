/*
 * Wi-Fi station.
 *
 * SSID and password come from wifi.conf through Zephyr's wifi_credentials
 * library (CONFIG_WIFI_CREDENTIALS_STATIC); a CONNECT_STORED request joins
 * the network. The ESP32 driver then runs DHCP and reconnects after drops,
 * and the connection manager reports when we are online (associated and
 * holding an IPv4 address).
 *
 * After a power-on reset the driver often gets stuck in "connecting": the
 * first attempt never ends, every further request is refused with
 * -EALREADY, and a disconnect request doesn't clear it either; a software
 * reset always does. A genuine failed attempt (no AP, wrong password) ends
 * with a disconnect event, so "connecting with no disconnect event for
 * STUCK_REBOOT_S" means stuck, and the hub reboots at once. While offline we
 * re-request every RETRY_AFTER, and after OFFLINE_REBOOT_S without a
 * connection the hub reboots anyway.
 *
 * Steps before that, since on 2026-12-24 the hub was offline for 5 minutes next
 * to a working access point and only the reboot helped:
 * - A lost link is noticed 5 s after the driver's disconnect event. The L4 event
 *   alone can come over a minute late: open TCP connections hold the address.
 * - Joined but without an address for DHCP_AFTER_S: DHCP starts again (its own
 *   retries back off up to 64 s, and the first request is often lost).
 * - Still offline after RESTART_AFTER_S, then every RESTART_EVERY_S: the Wi-Fi
 *   driver is stopped and started.
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/dhcpv4.h>
#include <esp_wifi.h>

#include "app.h"

LOG_MODULE_REGISTER(wifi, LOG_LEVEL_INF);

#define RETRY_AFTER_S    30
/* While offline the state is re-checked this often (see connect_work_handler) */
#define CHECK_EVERY      K_SECONDS(5)
#define STUCK_REBOOT_S   60
#define OFFLINE_REBOOT_S (5 * 60)
#define RESTART_AFTER_S  75     /* later than STUCK_REBOOT_S */
#define RESTART_EVERY_S  90
#define DHCP_AFTER_S     20

static struct net_if *sta_iface;
static struct net_mgmt_event_callback l4_cb;
static struct net_mgmt_event_callback wifi_cb;
static struct k_work_delayable connect_work;
static atomic_t online;
static uint32_t last_request_s;

/* Why the hub rebooted itself, kept in LP RAM across the reset (shown as the
 * reset cause by ota.c). Not a no-init plain RAM variable: power-on garbage
 * is rejected by the magic. */
#define NOTE_MAGIC 0x57494650u
static struct {
	uint32_t magic;
	char why[16];
	char link[32];          /* "<wifi state>/<dhcp state>" at the reboot */
	struct wifi_drop drop;  /* the outage that led to the reboot */
} note __attribute__((section(".rtc_noinit.diag")));

/* The current or last outage since boot, and the one before a recovery reboot */
static struct wifi_drop drop, prev_drop;
static uint32_t drops;
static char prev_link[32];

const char *wifi_prev_link(void)
{
	return prev_link;
}

void wifi_diag_get(struct wifi_drop *now, struct wifi_drop *before, uint32_t *count)
{
	*now = drop;
	*before = prev_drop;
	*count = drops;
}

/* The driver only logs the 802.11 reason code (at debug level). Its event
 * handler is called through the linker's --wrap (CMakeLists.txt) to note it:
 * the first one of an outage is why the link was lost, every further one is a
 * failed attempt to join again. Codes: wifi_err_reason_t in esp_wifi_types.
 */
void __real_esp_wifi_event_handler(const char *base, int32_t id, void *data, size_t size, uint32_t ticks);
void __wrap_esp_wifi_event_handler(const char *base, int32_t id, void *data, size_t size, uint32_t ticks);
void __wrap_esp_wifi_event_handler(const char *base, int32_t id, void *data, size_t size, uint32_t ticks)
{
	static bool joined;

	if (id == WIFI_EVENT_STA_CONNECTED) {
		joined = true;
	} else if (id == WIFI_EVENT_STA_DISCONNECTED && data != NULL) {
		uint8_t reason = ((const wifi_event_sta_disconnected_t *)data)->reason;

		if (joined) {
			drop = (struct wifi_drop){ .at = k_uptime_seconds(), .reason = reason };
			drops++;
			joined = false;
		} else {
			drop.fail_reason = reason;
			drop.fails++;
		}
	}
	__real_esp_wifi_event_handler(base, id, data, size, ticks);
}

const char *wifi_take_reboot_note(void)
{
	static char why[16];

	if (note.magic != NOTE_MAGIC) {
		return NULL;
	}
	note.magic = 0;
	prev_drop = note.drop;
	strncpy(prev_link, note.link, sizeof(prev_link) - 1);
	strncpy(why, note.why, sizeof(why) - 1);
	return why;
}
static uint32_t offline_since;
static uint32_t last_attempt_end;
static uint32_t last_restart_s;
static uint32_t last_dhcp_s;

static void reboot(const char *why, const char *code, const struct wifi_iface_status *st)
{
	snprintf(note.link, sizeof(note.link), "%s/%s", wifi_state_txt(st->state),
		 net_dhcpv4_state_name(sta_iface->config.dhcpv4.state));
	LOG_ERR("%s (wifi %s, dhcp %s), rebooting", why, wifi_state_txt(st->state),
		net_dhcpv4_state_name(sta_iface->config.dhcpv4.state));
	hub_reboot(code);
}

void hub_reboot(const char *code)
{
	note.magic = NOTE_MAGIC;
	strncpy(note.why, code, sizeof(note.why) - 1);
	note.why[sizeof(note.why) - 1] = '\0';
	note.drop = drop;
	history_flush();
	wallclock_keep();
	LOG_PANIC(); /* flush the deferred log before the reset */
	sys_reboot(SYS_REBOOT_COLD);
}

/* Associated and holding an IPv4 address: what the L4 "connected" event reports */
static bool really_online(const struct wifi_iface_status *st)
{
	return st->state == WIFI_STATE_COMPLETED &&
	       net_if_ipv4_get_global_addr(sta_iface, NET_ADDR_PREFERRED) != NULL;
}

static void set_online(void)
{
	char addr[NET_IPV4_ADDR_LEN] = "?";
	struct in_addr *ip = net_if_ipv4_get_global_addr(sta_iface, NET_ADDR_PREFERRED);

	if (ip != NULL) {
		net_addr_ntop(AF_INET, ip, addr, sizeof(addr));
	}
	atomic_set(&online, 1);
	status_led_set(STATUS_LED_ONLINE);
	LOG_INF("Online: http://%s/", addr);
	ota_online();
}

static void set_offline(void)
{
	if (atomic_set(&online, 0) != 0) {
		offline_since = k_uptime_seconds();
		status_led_set(STATUS_LED_CONNECTING);
	}
}

static void connect_work_handler(struct k_work *work)
{
	struct wifi_iface_status st = { 0 };
	int ret;

	ARG_UNUSED(work);

	(void)net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, sta_iface, &st, sizeof(st));
	if (atomic_get(&online)) {
		if (st.state == WIFI_STATE_COMPLETED) {
			return;
		}
		/* after a disconnect event: the driver isn't back yet */
		LOG_WRN("Link lost");
		set_offline();
	}
	if (really_online(&st)) {
		/* The link is up with an address but the L4 event never reached us
		 * (net_mgmt events can be dropped when the queue is full): without
		 * this the hub would sit "offline" until the 5-minute reboot. */
		LOG_WRN("Link is up but no L4 event was seen, recovering");
		set_online();
		return;
	}
	if (k_uptime_seconds() - offline_since >= OFFLINE_REBOOT_S) {
		reboot("Offline for 5 min", "wifi-offline", &st);
	}
	/* The ESP32 driver reports "connecting" as SCANNING */
	if (st.state == WIFI_STATE_SCANNING &&
	    k_uptime_seconds() - MAX(offline_since, last_attempt_end) >= STUCK_REBOOT_S) {
		reboot("Driver stuck connecting", "wifi-stuck", &st);
	}

	if (st.state == WIFI_STATE_COMPLETED) {
		if (k_uptime_seconds() - MAX(MAX(offline_since, last_attempt_end), last_dhcp_s) >= DHCP_AFTER_S) {
			last_dhcp_s = k_uptime_seconds();
			LOG_WRN("Joined but no address, restarting DHCP");
			net_dhcpv4_restart(sta_iface);
		}
	}
	if (last_restart_s > offline_since ?
	    k_uptime_seconds() - last_restart_s >= RESTART_EVERY_S :
	    k_uptime_seconds() - offline_since >= RESTART_AFTER_S) {
		last_restart_s = k_uptime_seconds();
		drop.restarts++;
		LOG_WRN("Still offline, restarting the Wi-Fi driver");
		/* the connect request below starts it again */
		(void)esp_wifi_stop();
		last_request_s = 0;
	}

	if (k_uptime_seconds() - last_request_s >= RETRY_AFTER_S || last_request_s == 0) {
		last_request_s = k_uptime_seconds();
		LOG_INF("Connecting to \"%s\"", CONFIG_WIFI_CREDENTIALS_STATIC_SSID);
		ret = net_mgmt(NET_REQUEST_WIFI_CONNECT_STORED, sta_iface, NULL, 0);
		if (ret && ret != -EALREADY) {
			LOG_WRN("Connect request failed (%d)", ret);
		}
	}
	k_work_reschedule(&connect_work, CHECK_EVERY);
}

static void l4_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			     struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (event == NET_EVENT_L4_CONNECTED) {
		set_online();
	} else {
		LOG_WRN("Offline, driver is reconnecting");
		set_offline();
		k_work_reschedule(&connect_work, CHECK_EVERY);
	}
}

/* Every attempt of the driver that fails ends with a disconnect event */
static void wifi_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			       struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(event);
	ARG_UNUSED(iface);

	last_attempt_end = k_uptime_seconds();
	k_work_schedule(&connect_work, CHECK_EVERY); /* keeps an earlier check */
}

int wifi_start(void)
{
	sta_iface = net_if_get_first_wifi();
	if (sta_iface == NULL) {
		LOG_ERR("No Wi-Fi interface");
		return -ENODEV;
	}

	k_work_init_delayable(&connect_work, connect_work_handler);
	net_mgmt_init_event_callback(&l4_cb, l4_event_handler,
				     NET_EVENT_L4_CONNECTED | NET_EVENT_L4_DISCONNECTED);
	net_mgmt_add_event_callback(&l4_cb);
	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	status_led_set(STATUS_LED_CONNECTING);
	k_work_schedule(&connect_work, K_NO_WAIT);
	return 0;
}

bool wifi_is_online(void)
{
	return atomic_get(&online) != 0;
}

struct net_if *wifi_iface(void)
{
	return sta_iface;
}
