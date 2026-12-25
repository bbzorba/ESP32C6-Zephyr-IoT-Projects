/*
 * HTTP server: the dashboard page and a small JSON API, encoded with
 * Zephyr's JSON library.
 *
 *   All /api calls need the X-Hub-Token header (CONFIG_APP_API_TOKEN).
 *   GET  /             dashboard (gzipped, served from flash, no data)
 *   GET  /api/status   hub + BME688 readings, Wi-Fi, scan state
 *   GET  /api/devices  LAN device list
 *   POST /api/scan     start a LAN scan now
 *   POST /api/node     sensor report from a client node (nodes.c)
 *   GET  /api/nodes    latest report of every node
 *   POST /api/co2/calibrate  SCD40 forced recalibration, body: reference ppm
 *   GET  /api/calibration  stored sensor offsets + auto-calibration state (calib.c)
 *   POST /api/calibrate    JSON {"action":"auto|set|reset", ...} sensor calibration
 *   POST /api/ota/open opens the mcumgr (OTA, UDP 1337) window (ota.c)
 *   /api/node-ota/{begin,chunk,finish,status} firmware update of the BLE node (node_ota.c)
 */

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/data/json.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>

#include "app.h"

LOG_MODULE_REGISTER(web_api, LOG_LEVEL_INF);

static uint8_t index_html_gz[] = {
#include "index.html.gz.inc"
};

static struct http_resource_detail_static index_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_encoding = "gzip",
		.content_type = "text/html",
	},
	.static_data = index_html_gz,
	.static_data_len = sizeof(index_html_gz),
};

/* --- /api/status --- */

struct env_json {
	bool present;
	bool ok;
	uint32_t at;
	double temp_c;
	double humidity;
	double pressure_hpa;
	bool co2_present;
	bool co2_ok;
	uint32_t co2_at;
	uint32_t co2_ppm;
	int32_t co2_pressure_hpa;
	char co2_cal[48];
	int32_t err;            /* BME688 failures, see struct bme688_diag */
	uint32_t err_at;
	uint32_t fails;
	uint32_t recoveries;
	int32_t gas_err;
	uint32_t gas_raw;
	double gas_kohm;        /* 0 = none */
};

struct wifi_json {
	bool online;
	char ssid[WIFI_SSID_MAX_LEN + 1];
	int32_t rssi;
	uint32_t channel;
	char ip[NET_IPV4_ADDR_LEN];
	char mac[18];
	uint32_t drops;         /* wifi_diag_get() */
	uint32_t drop_at;
	uint32_t drop_reason;
	uint32_t fails;
	uint32_t fail_reason;
	uint32_t restarts;
	uint32_t prev_reason;   /* outage before a wifi-* reboot */
	uint32_t prev_fails;
	uint32_t prev_fail_reason;
	const char *prev_link;  /* Wi-Fi/DHCP state at that reboot */
};

struct lr_json {
	bool online;
	double lux;
	int moisture[8]; /* percent, -1 = no reading */
	size_t moisture_len;
	int32_t gas_mv; /* MQ-2 AO mV, -1 = N/A */
	bool gas_alarm;
	bool gas_warmup;
	uint32_t heartbeat;
	uint32_t age_s;
	int32_t rssi; /* dBm, 0 = unknown */
};

struct scan_json {
	bool running;
	uint32_t progress;
	uint32_t total;
	uint32_t last_end;
	uint32_t next_at;
	uint32_t duration_ms;
	uint32_t interval_min;
};

struct status_json {
	uint32_t now;
	char fw[16];
	bool fw_confirmed;
	char bl[24];
	char reset[16];
	bool chip_ok;
	double chip_temp_c;
	double cpu_load_pct;
	double heap_pct;
	double heap_peak_pct;
	uint32_t stack_min_free;
	const char *stack_min_thread;
	const char *stack_low;
	struct env_json env;
	struct wifi_json wifi;
	struct scan_json scan;
	struct lr_json living_room;
	uint32_t mqtt_ok_at;
	int32_t mqtt_err;
	uint32_t mqtt_drops;
	int32_t mqtt_why;
	int32_t mqtt_why_rc;
	uint32_t mqtt_pings;
	uint32_t mqtt_pongs;
	uint32_t mqtt_age;
	uint32_t mqtt_rx;
	uint32_t mqtt_connects;
	uint32_t mqtt_fails;
	int32_t mqtt_fail_stage;
	int32_t mqtt_fail_rc;
	uint32_t mqtt_connack_ms;
	uint32_t mqtt_connack_max_ms;
	uint32_t mqtt_addrs;
};

static const struct json_obj_descr env_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct env_json, present, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, ok, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, temp_c, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, humidity, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, pressure_hpa, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_present, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_ok, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_ppm, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_pressure_hpa, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_cal, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct env_json, err, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct env_json, err_at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, fails, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, recoveries, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, gas_err, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct env_json, gas_raw, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct env_json, gas_kohm, JSON_TOK_DOUBLE_FP),
};

static const struct json_obj_descr wifi_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct wifi_json, online, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, ssid, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, rssi, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, channel, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, ip, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, mac, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, drops, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, drop_at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, drop_reason, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, fails, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, fail_reason, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, restarts, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, prev_reason, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, prev_fails, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, prev_fail_reason, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct wifi_json, prev_link, JSON_TOK_STRING),
};

static const struct json_obj_descr lr_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct lr_json, online, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct lr_json, lux, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_ARRAY(struct lr_json, moisture, 8, moisture_len, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct lr_json, gas_mv, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct lr_json, gas_alarm, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct lr_json, gas_warmup, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct lr_json, heartbeat, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct lr_json, age_s, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct lr_json, rssi, JSON_TOK_NUMBER),
};

static const struct json_obj_descr scan_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct scan_json, running, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct scan_json, progress, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct scan_json, total, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct scan_json, last_end, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct scan_json, next_at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct scan_json, duration_ms, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct scan_json, interval_min, JSON_TOK_UINT),
};

static const struct json_obj_descr status_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct status_json, now, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, fw, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct status_json, fw_confirmed, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct status_json, bl, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct status_json, reset, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct status_json, chip_ok, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct status_json, chip_temp_c, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct status_json, cpu_load_pct, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct status_json, heap_pct, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct status_json, heap_peak_pct, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct status_json, stack_min_free, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, stack_min_thread, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct status_json, stack_low, JSON_TOK_STRING),
	JSON_OBJ_DESCR_OBJECT(struct status_json, env, env_descr),
	JSON_OBJ_DESCR_OBJECT(struct status_json, wifi, wifi_descr),
	JSON_OBJ_DESCR_OBJECT(struct status_json, scan, scan_descr),
	JSON_OBJ_DESCR_OBJECT(struct status_json, living_room, lr_descr),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_ok_at, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_err, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_drops, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_why, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_why_rc, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_pings, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_pongs, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_age, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_rx, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_connects, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_fails, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_fail_stage, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_fail_rc, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_connack_ms, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_connack_max_ms, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct status_json, mqtt_addrs, JSON_TOK_UINT),
};

/* --- /api/devices --- */

struct devices_json {
	uint32_t now;
	struct lan_device devices[CONFIG_APP_MAX_DEVICES];
	size_t devices_len;
};

static const struct json_obj_descr device_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct lan_device, ip, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct lan_device, mac, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct lan_device, name, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct lan_device, online, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct lan_device, self, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM_NAMED(struct lan_device, "first", first_seen, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM_NAMED(struct lan_device, "last", last_seen, JSON_TOK_UINT),
};

static const struct json_obj_descr devices_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct devices_json, now, JSON_TOK_UINT),
	JSON_OBJ_DESCR_OBJ_ARRAY(struct devices_json, devices, CONFIG_APP_MAX_DEVICES,
				 devices_len, device_descr, ARRAY_SIZE(device_descr)),
};

/* Responses are encoded into static buffers: the server handles one request
 * at a time, and the body must outlive the handler call.
 */
static struct status_json status;
static struct devices_json devices;
static char status_buf[1792];
static char devices_buf[CONFIG_APP_MAX_DEVICES * 160 + 64];

static void fill_status(void)
{
	struct net_if *iface = wifi_iface();
	struct wifi_iface_status wst = { 0 };
	struct lan_scan_info scan;
	struct readings r;

	memset(&status, 0, sizeof(status));
	status.now = k_uptime_seconds();
	status.mqtt_ok_at = mqtt_pub_last_ok();
	status.mqtt_err = mqtt_pub_last_err();
	mqtt_pub_drops(&status.mqtt_drops, &status.mqtt_why, &status.mqtt_why_rc);
	{
		uint32_t d[4];

		mqtt_pub_diag(d);
		status.mqtt_pings = d[0];
		status.mqtt_pongs = d[1];
		status.mqtt_age = d[2];
		status.mqtt_rx = d[3];

		struct mqtt_conn_diag c;

		mqtt_pub_conn_diag(&c);
		status.mqtt_connects = c.connects;
		status.mqtt_fails = c.fails;
		status.mqtt_fail_stage = c.fail_stage;
		status.mqtt_fail_rc = c.fail_rc;
		status.mqtt_connack_ms = c.connack_ms;
		status.mqtt_connack_max_ms = c.connack_max_ms;
		status.mqtt_addrs = c.addrs;
	}
	strncpy(status.fw, ota_version(), sizeof(status.fw) - 1);
	status.fw_confirmed = ota_confirmed();
	strncpy(status.bl, bl_update_result(), sizeof(status.bl) - 1);
	strncpy(status.reset, ota_reset_cause(), sizeof(status.reset) - 1);

	sensors_get(&r);
	status.chip_ok = r.chip_ok;
	status.chip_temp_c = r.chip_temp_c;
	status.cpu_load_pct = r.cpu_load_pct;
	status.heap_pct = r.heap_pct;
	status.heap_peak_pct = r.heap_peak_pct;
	status.stack_min_free = r.stack_min_free;
	status.stack_min_thread = r.stack_min_thread ? r.stack_min_thread : "";
	status.stack_low = r.stack_low ? r.stack_low : "";
	status.env = (struct env_json){
		.present = r.env_state != -ENODEV,
		.ok = r.env_state == 0,
		.at = r.at,
		.temp_c = r.temp_c,
		.humidity = r.humidity,
		.pressure_hpa = r.pressure_hpa,
		.co2_present = r.co2_state != -ENODEV,
		.co2_ok = r.co2_state == 0,
		.co2_at = r.at,
		.co2_ppm = r.co2_state == 0 ? r.co2_ppm : 0,
	};
	{
		int hpa;

		scd40_status(status.env.co2_cal, sizeof(status.env.co2_cal), &hpa);
		status.env.co2_pressure_hpa = hpa;
	}
	{
		struct bme688_diag d;

		bme688_diag_get(&d);
		status.env.err = d.err;
		status.env.err_at = d.err_at;
		status.env.fails = d.fails;
		status.env.recoveries = d.recoveries;
		status.env.gas_err = d.gas_err;
		status.env.gas_raw = d.gas_raw;
		status.env.gas_kohm = r.gas_ohm / 1000.0;
	}

	status.living_room = (struct lr_json){
		.online = r.lr_online,
		.lux = r.lr_online ? r.lux : 0,
		.gas_mv = r.lr_gas_mv,
		.gas_alarm = r.lr_gas_alarm,
		.gas_warmup = r.lr_gas_warmup,
		.heartbeat = r.lr_heartbeat,
		.age_s = r.lr_age_s,
		.rssi = r.lr_rssi,
	};
	if (r.lr_online) {
		status.living_room.moisture_len = r.lr_moist_n;
		for (int i = 0; i < r.lr_moist_n; i++) {
			status.living_room.moisture[i] =
				r.lr_moist[i] <= 100 ? r.lr_moist[i] : -1;
		}
	}

	status.wifi.online = wifi_is_online();
	{
		struct wifi_drop now, before;

		wifi_diag_get(&now, &before, &status.wifi.drops);
		status.wifi.drop_at = now.at;
		status.wifi.drop_reason = now.reason;
		status.wifi.fails = now.fails;
		status.wifi.fail_reason = now.fail_reason;
		status.wifi.restarts = now.restarts;
		status.wifi.prev_reason = before.reason;
		status.wifi.prev_fails = before.fails;
		status.wifi.prev_fail_reason = before.fail_reason;
		status.wifi.prev_link = wifi_prev_link();
	}
	if (iface != NULL) {
		struct net_linkaddr *ll = net_if_get_link_addr(iface);
		struct in_addr *ip = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);

		snprintf(status.wifi.mac, sizeof(status.wifi.mac), "%02x:%02x:%02x:%02x:%02x:%02x",
			 ll->addr[0], ll->addr[1], ll->addr[2], ll->addr[3], ll->addr[4],
			 ll->addr[5]);
		if (ip != NULL) {
			net_addr_ntop(AF_INET, ip, status.wifi.ip, sizeof(status.wifi.ip));
		}
		if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &wst, sizeof(wst)) == 0 &&
		    wst.state >= WIFI_STATE_ASSOCIATED) {
			memcpy(status.wifi.ssid, wst.ssid, MIN(wst.ssid_len, WIFI_SSID_MAX_LEN));
			status.wifi.rssi = wst.rssi;
			status.wifi.channel = wst.channel;
		}
	}

	lan_scan_snapshot(NULL, 0, &scan);
	status.scan = (struct scan_json){
		.running = scan.running,
		.progress = scan.progress,
		.total = scan.total,
		.last_end = scan.last_end,
		.next_at = sampler_next_scan_at(),
		.duration_ms = scan.duration_ms,
		.interval_min = sampler_scan_interval_min(),
	};
}

HTTP_SERVER_REGISTER_HEADER_CAPTURE(hub_token_hdr, "X-Hub-Token");

/* Constant-time check of X-Hub-Token against CONFIG_APP_API_TOKEN.
 * An empty configured token refuses everything.
 */
#define AUTH_MAX_FAILS   5
#define AUTH_LOCKOUT_MS  5000
#define AUTH_WINDOW_MS   60000

static uint32_t auth_fails;
static int64_t auth_first_fail, auth_locked_until;

static bool authorized_check(const struct http_request_ctx *req);

/* Global failed-auth counter: 5 failures within 60 s lock every API call out
 * for 5 s and log a warning (no per-IP table, the hub is LAN-only).
 */
static bool authorized(const struct http_request_ctx *req)
{
	int64_t now = k_uptime_get();

	if (now < auth_locked_until) {
		return false;
	}
	if (authorized_check(req)) {
		auth_fails = 0;
		return true;
	}
	if (auth_fails == 0 || now - auth_first_fail > AUTH_WINDOW_MS) {
		auth_fails = 0;
		auth_first_fail = now;
	}
	auth_fails++;
	LOG_WRN("API auth failed (%u in window)", auth_fails);
	if (auth_fails >= AUTH_MAX_FAILS) {
		LOG_WRN("Repeated 401s: API locked for %d ms", AUTH_LOCKOUT_MS);
		auth_locked_until = now + AUTH_LOCKOUT_MS;
		auth_fails = 0;
	}
	return false;
}

static bool authorized_check(const struct http_request_ctx *req)
{
	const char *tok = CONFIG_APP_API_TOKEN;
	size_t tlen = strlen(tok);
	uint8_t diff = 1;

	if (tlen == 0) {
		return false;
	}
	for (size_t i = 0; i < req->header_count; i++) {
		const struct http_header *h = &req->headers[i];

		if (h->name != NULL && h->value != NULL && strcasecmp(h->name, "X-Hub-Token") == 0) {
			size_t vlen = strlen(h->value);

			diff = vlen != tlen;
			for (size_t j = 0; j < tlen; j++) {
				diff |= (uint8_t)(tok[j] ^ h->value[j % (vlen ? vlen : 1)]);
			}
			break;
		}
	}
	return diff == 0;
}

/* Zephyr hands the captured headers over in the first callback of a request
 * only (not in the final one), so the verdict is kept per client connection.
 */
static struct { const void *client; bool ok; } auth_slots[2 * CONFIG_HTTP_SERVER_MAX_CLIENTS];

static void auth_note(struct http_client_ctx *client, const struct http_request_ctx *req)
{
	size_t free_i = ARRAY_SIZE(auth_slots), i;

	if (req->headers_status == HTTP_HEADER_STATUS_NONE) {
		return;
	}
	for (i = 0; i < ARRAY_SIZE(auth_slots); i++) {
		if (auth_slots[i].client == client) {
			break;
		}
		if (auth_slots[i].client == NULL && free_i == ARRAY_SIZE(auth_slots)) {
			free_i = i;
		}
	}
	if (i == ARRAY_SIZE(auth_slots)) {
		i = free_i == ARRAY_SIZE(auth_slots) ? 0 : free_i;
		auth_slots[i].client = client;
	}
	auth_slots[i].ok = authorized(req);
}

static bool auth_ok(struct http_client_ctx *client, const struct http_request_ctx *req)
{
	for (size_t i = 0; i < ARRAY_SIZE(auth_slots); i++) {
		if (auth_slots[i].client == client) {
			return auth_slots[i].ok;
		}
	}
	return false;
}

static void deny(struct http_response_ctx *rsp)
{
	rsp->status = HTTP_401_UNAUTHORIZED;
	rsp->body_len = 0;
	rsp->final_chunk = true;
}

static const struct http_header json_headers[] = {
	{ .name = "Content-Type", .value = "application/json" },
	{ .name = "Cache-Control", .value = "no-store" },
	{ .name = "X-Content-Type-Options", .value = "nosniff" },
	{ .name = "Referrer-Policy", .value = "no-referrer" },
	{ .name = "Content-Security-Policy", .value = "default-src 'none'" },
	{ .name = "X-Frame-Options", .value = "DENY" },
};

static void json_response(struct http_response_ctx *rsp, const char *body, int ret)
{
	if (ret < 0) {
		LOG_ERR("JSON encoding failed (%d)", ret);
		rsp->status = HTTP_500_INTERNAL_SERVER_ERROR;
		rsp->body_len = 0;
	} else {
		rsp->status = HTTP_200_OK;
		rsp->headers = json_headers;
		rsp->header_count = ARRAY_SIZE(json_headers);
		rsp->body = (const uint8_t *)body;
		rsp->body_len = strlen(body);
	}
	rsp->final_chunk = true;
}

/* GET handlers ignore any payload and answer on the final callback */
static int status_handler(struct http_client_ctx *client, enum http_data_status status_,
			  const struct http_request_ctx *req, struct http_response_ctx *rsp,
			  void *user_data)
{
	auth_note(client, req);
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		fill_status();
		json_response(rsp, status_buf,
			      json_obj_encode_buf(status_descr, ARRAY_SIZE(status_descr), &status,
						  status_buf, sizeof(status_buf)));
	}
	return 0;
}

static int devices_handler(struct http_client_ctx *client, enum http_data_status status_,
			   const struct http_request_ctx *req, struct http_response_ctx *rsp,
			   void *user_data)
{
	auth_note(client, req);
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		sampler_page_seen();
		devices.now = k_uptime_seconds();
		devices.devices_len = lan_scan_snapshot(devices.devices,
							ARRAY_SIZE(devices.devices), NULL);
		json_response(rsp, devices_buf,
			      json_obj_encode_buf(devices_descr, ARRAY_SIZE(devices_descr),
						  &devices, devices_buf, sizeof(devices_buf)));
	}
	return 0;
}

static int scan_handler(struct http_client_ctx *client, enum http_data_status status_,
			const struct http_request_ctx *req, struct http_response_ctx *rsp,
			void *user_data)
{
	auth_note(client, req);
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		bool started;

		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		started = lan_scan_request();

		LOG_INF("Manual scan requested (%s)", started ? "started" : "already running");
		json_response(rsp, started ? "{\"started\":true}" : "{\"started\":false}", 0);
	}
	return 0;
}

static int ota_open_handler(struct http_client_ctx *client, enum http_data_status status_,
			    const struct http_request_ctx *req, struct http_response_ctx *rsp,
			    void *user_data)
{
	auth_note(client, req);
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		ota_window_open();
		json_response(rsp, "{\"open\":true,\"seconds\":"
			      STRINGIFY(CONFIG_APP_OTA_WINDOW_S) "}", 0);
	}
	return 0;
}

/* ---- Node firmware update relay (node_ota.c) -------------------------------
 *   POST /api/node-ota/begin   body: size u32 LE + the image's MCUboot hash (32/48/64 B, as mcumgr lists it)
 *   POST /api/node-ota/chunk   body: offset u32 LE + up to NODE_OTA_CHUNK_MAX bytes
 *   POST /api/node-ota/finish  mark for test + reset the node
 *   GET  /api/node-ota/status  progress / outcome
 * All need X-Hub-Token and an open OTA window (POST /api/ota/open).
 */
enum nota_op { NOTA_BEGIN, NOTA_CHUNK, NOTA_FINISH };

static char nota_json[256];

static int nota_http_status(int err)
{
	switch (err) {
	case -EINVAL:
	case -EBADMSG:
		return HTTP_400_BAD_REQUEST;
	case -EBUSY:
	case -ESPIPE:
	case -EALREADY:
	case -ECANCELED:
		return HTTP_409_CONFLICT;
	case -ENOTCONN:
		return HTTP_503_SERVICE_UNAVAILABLE;
	case -ETIMEDOUT:
		return HTTP_504_GATEWAY_TIMEOUT;
	default:
		return HTTP_502_BAD_GATEWAY;
	}
}

static void nota_reply(struct http_response_ctx *rsp, int err, uint32_t off)
{
	int n;

	if (err == 0) {
		n = snprintf(nota_json, sizeof(nota_json), "{\"ok\":true,\"off\":%u}", (unsigned int)off);
		rsp->status = HTTP_200_OK;
	} else {
		n = snprintf(nota_json, sizeof(nota_json), "{\"ok\":false,\"err\":%d,\"off\":%u}", err,
			     (unsigned int)off);
		rsp->status = nota_http_status(err);
	}
	rsp->headers = json_headers;
	rsp->header_count = ARRAY_SIZE(json_headers);
	rsp->body = (const uint8_t *)nota_json;
	rsp->body_len = n > 0 ? MIN((size_t)n, sizeof(nota_json) - 1) : 0;
	rsp->final_chunk = true;
}

static int nota_post(struct http_client_ctx *client, enum http_data_status status_,
		     const struct http_request_ctx *req, struct http_response_ctx *rsp,
		     enum nota_op op)
{
	auth_note(client, req);
	static uint8_t body[4 + NODE_OTA_CHUNK_MAX];
	static size_t len;
	static bool over;

	if (status_ == HTTP_SERVER_DATA_ABORTED) {
		len = 0;
		over = false;
		return 0;
	}
	if (req->data_len <= sizeof(body) - len) {
		memcpy(body + len, req->data, req->data_len);
		len += req->data_len;
	} else {
		over = true;
	}
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		bool ok = auth_ok(client, req), big = over;
		size_t n = len;
		uint32_t off = 0;
		int err;

		len = 0;
		over = false;
		if (!ok) {
			deny(rsp);
			return 0;
		}
		if (!ota_window_active()) {
			rsp->status = HTTP_403_FORBIDDEN; /* OTA window closed */
			rsp->body_len = 0;
			rsp->final_chunk = true;
			return 0;
		}
		if (big) {
			err = -EINVAL;
		} else if (op == NOTA_BEGIN) {
			err = (n == 36 || n == 52 || n == 68) ? node_ota_begin(sys_get_le32(body), body + 4, n - 4)
							    : -EINVAL;
		} else if (op == NOTA_CHUNK) {
			err = n > 4 ? node_ota_chunk(sys_get_le32(body), body + 4, n - 4, &off)
				    : -EINVAL;
		} else {
			err = n == 0 ? node_ota_finish() : -EINVAL;
		}
		nota_reply(rsp, err, off);
	}
	return 0;
}

static int nota_begin_handler(struct http_client_ctx *client, enum http_data_status status_,
			      const struct http_request_ctx *req, struct http_response_ctx *rsp,
			      void *user_data)
{
	return nota_post(client, status_, req, rsp, NOTA_BEGIN);
}

static int nota_chunk_handler(struct http_client_ctx *client, enum http_data_status status_,
			      const struct http_request_ctx *req, struct http_response_ctx *rsp,
			      void *user_data)
{
	return nota_post(client, status_, req, rsp, NOTA_CHUNK);
}

static int nota_finish_handler(struct http_client_ctx *client, enum http_data_status status_,
			       const struct http_request_ctx *req, struct http_response_ctx *rsp,
			       void *user_data)
{
	return nota_post(client, status_, req, rsp, NOTA_FINISH);
}

static int nota_status_handler(struct http_client_ctx *client, enum http_data_status status_,
			       const struct http_request_ctx *req, struct http_response_ctx *rsp,
			       void *user_data)
{
	auth_note(client, req);
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		json_response(rsp, nota_json, node_ota_status(nota_json, sizeof(nota_json)) < 0 ? -1 : 0);
	}
	return 0;
}

static int node_post_handler(struct http_client_ctx *client, enum http_data_status status_,
			     const struct http_request_ctx *req, struct http_response_ctx *rsp,
			     void *user_data)
{
	auth_note(client, req);
	/* The body can arrive in several chunks */
	static char body[2048];
	static size_t len;

	if (status_ == HTTP_SERVER_DATA_ABORTED) {
		len = 0;
		return 0;
	}

	if (len + req->data_len >= sizeof(body)) {
		len = 0;
		return -ENOMEM;
	}
	memcpy(body + len, req->data, req->data_len);
	len += req->data_len;

	if (status_ == HTTP_SERVER_DATA_FINAL) {
		int ret;

		if (!auth_ok(client, req)) {
			len = 0;
			deny(rsp);
			return 0;
		}
		ret = nodes_report(body, len);
		len = 0;
		if (ret) {
			rsp->status = HTTP_400_BAD_REQUEST;
			rsp->final_chunk = true;
		} else {
			json_response(rsp, "{\"ok\":true}", 0);
		}
	}
	return 0;
}

/* POST /api/co2/calibrate, body: reference ppm (default 420 = outdoor air) */
static int co2_cal_handler(struct http_client_ctx *client, enum http_data_status status_,
			   const struct http_request_ctx *req, struct http_response_ctx *rsp,
			   void *user_data)
{
	auth_note(client, req);
	static char body[16];
	static size_t len;

	if (status_ == HTTP_SERVER_DATA_ABORTED) {
		len = 0;
		return 0;
	}
	if (req->data_len > 0 && len + req->data_len < sizeof(body)) {
		memcpy(body + len, req->data, req->data_len);
		len += req->data_len;
	}
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		int ppm, ret;

		if (!auth_ok(client, req)) {
			len = 0;
			deny(rsp);
			return 0;
		}
		body[len] = '\0';
		ppm = len > 0 ? atoi(body) : 420;
		len = 0;
		ret = scd40_calibrate(ppm);
		LOG_INF("CO2 recalibration to %d ppm requested (%d)", ppm, ret);
		if (ret) {
			rsp->status = ret == -ENODEV ? HTTP_503_SERVICE_UNAVAILABLE : HTTP_400_BAD_REQUEST;
			rsp->final_chunk = true;
		} else {
			json_response(rsp, "{\"queued\":true}", 0);
		}
	}
	return 0;
}

/* GET /api/calibration (read-only) */
static int calib_get_handler(struct http_client_ctx *client, enum http_data_status status_,
			     const struct http_request_ctx *req, struct http_response_ctx *rsp,
			     void *user_data)
{
	auth_note(client, req);
	static char buf[512];

	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		json_response(rsp, buf, calib_encode(buf, sizeof(buf)));
	}
	return 0;
}

struct cal_req {
	char action[8];
	double bme_t, bme_rh, bme_p, scd_t;
	bool asc;
	double ref_t, ref_rh, ref_p;
	double bme_t_gain, bme_rh_gain;
};

static const struct json_obj_descr cal_req_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct cal_req, action, JSON_TOK_STRING_BUF),
	JSON_OBJ_DESCR_PRIM(struct cal_req, bme_t, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, bme_rh, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, bme_p, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, scd_t, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, asc, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct cal_req, ref_t, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, ref_rh, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, ref_p, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, bme_t_gain, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct cal_req, bme_rh_gain, JSON_TOK_DOUBLE_FP),
};

/* POST /api/calibrate, JSON body (all numbers validated in calib.c):
 *   {"action":"auto"[,"ref_t":C][,"ref_rh":%][,"ref_p":hPa]}  5 min BME688 auto calibration
 *   {"action":"set"[,"bme_t"][,"bme_rh"][,"bme_p"][,"scd_t"][,"asc":bool]
 *    [,"bme_t_gain"][,"bme_rh_gain"]}  explicit offsets; a gain (0.5..1.5) selects the
 *    two-point linear BME688 mode (T = g*raw + bme_t, RH = g*raw + bme_rh), 0 = off
 *   {"action":"reset"}  BME688 offsets back to 0
 */
static int calib_post_handler(struct http_client_ctx *client, enum http_data_status status_,
			      const struct http_request_ctx *req, struct http_response_ctx *rsp,
			      void *user_data)
{
	auth_note(client, req);
	static char body[256];
	static size_t len;
	static bool overflow;

	if (status_ == HTTP_SERVER_DATA_ABORTED) {
		len = 0;
		overflow = false;
		return 0;
	}
	if (len + req->data_len < sizeof(body)) {
		memcpy(body + len, req->data, req->data_len);
		len += req->data_len;
	} else {
		overflow = true;
	}
	if (status_ == HTTP_SERVER_DATA_FINAL) {
		struct cal_req c;
		int64_t m;
		int ret = -EINVAL;
		bool ok = auth_ok(client, req), big = overflow;

		body[len] = '\0';
		memset(&c, 0, sizeof(c));
		m = ok && !big ? json_obj_parse(body, len, cal_req_descr, ARRAY_SIZE(cal_req_descr), &c) : -1;
		len = 0;
		overflow = false;
		if (!ok) {
			deny(rsp);
			return 0;
		}
		if (m > 0 && (m & BIT(0))) {
			if (strcmp(c.action, "auto") == 0) {
				struct calib_ref ref = {
					.have_t = m & BIT(6), .t = c.ref_t,
					.have_rh = m & BIT(7), .rh = c.ref_rh,
					.have_p = m & BIT(8), .p = c.ref_p,
				};

				ret = calib_auto_start(&ref);
			} else if (strcmp(c.action, "set") == 0 &&
				   (m & (BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(9) | BIT(10)))) {
				bool asc = c.asc;

				ret = 0;
				if (m & (BIT(9) | BIT(10))) {
					ret = calib_set_gains((m & BIT(9)) ? &c.bme_t_gain : NULL,
							      (m & BIT(10)) ? &c.bme_rh_gain : NULL);
				}
				if (ret == 0 && (m & (BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5)))) {
					ret = calib_set((m & BIT(1)) ? &c.bme_t : NULL,
							(m & BIT(2)) ? &c.bme_rh : NULL,
							(m & BIT(3)) ? &c.bme_p : NULL,
							(m & BIT(4)) ? &c.scd_t : NULL,
							(m & BIT(5)) ? &asc : NULL);
				}
			} else if (strcmp(c.action, "reset") == 0) {
				ret = calib_reset_bme();
			}
		}
		LOG_INF("Calibration request '%s' -> %d", m > 0 && (m & BIT(0)) ? c.action : "?", ret);
		if (ret) {
			rsp->status = ret == -ENODEV || ret == -ENOTSUP ? HTTP_503_SERVICE_UNAVAILABLE
									: HTTP_400_BAD_REQUEST;
			rsp->final_chunk = true;
		} else {
			json_response(rsp, "{\"ok\":true}", 0);
		}
	}
	return 0;
}

static int nodes_get_handler(struct http_client_ctx *client, enum http_data_status status_,
			     const struct http_request_ctx *req, struct http_response_ctx *rsp,
			     void *user_data)
{
	auth_note(client, req);
	static char buf[4 * 1400];

	if (status_ == HTTP_SERVER_DATA_FINAL) {
		if (!auth_ok(client, req)) {
			deny(rsp);
			return 0;
		}
		json_response(rsp, buf, nodes_encode(buf, sizeof(buf)));
	}
	return 0;
}

static struct http_resource_detail_dynamic node_post_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = node_post_handler,
};

static struct http_resource_detail_dynamic nodes_get_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = nodes_get_handler,
};

static struct http_resource_detail_dynamic status_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = status_handler,
};

static struct http_resource_detail_dynamic devices_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = devices_handler,
};

static struct http_resource_detail_dynamic co2_cal_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = co2_cal_handler,
};

static struct http_resource_detail_dynamic calib_get_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = calib_get_handler,
};

static struct http_resource_detail_dynamic calib_post_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = calib_post_handler,
};

static struct http_resource_detail_dynamic scan_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = scan_handler,
};

static struct http_resource_detail_dynamic ota_open_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = ota_open_handler,
};

static struct http_resource_detail_dynamic nota_begin_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = nota_begin_handler,
};

static struct http_resource_detail_dynamic nota_chunk_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = nota_chunk_handler,
};

static struct http_resource_detail_dynamic nota_finish_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_POST),
	},
	.cb = nota_finish_handler,
};

static struct http_resource_detail_dynamic nota_status_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
	},
	.cb = nota_status_handler,
};

static uint16_t http_port = CONFIG_APP_HTTP_PORT;

HTTP_SERVICE_DEFINE(hub_http_service, NULL, &http_port, CONFIG_HTTP_SERVER_MAX_CLIENTS, 10,
		    NULL, NULL, NULL);

HTTP_RESOURCE_DEFINE(index_res, hub_http_service, "/", &index_detail);
HTTP_RESOURCE_DEFINE(status_res, hub_http_service, "/api/status", &status_detail);
HTTP_RESOURCE_DEFINE(devices_res, hub_http_service, "/api/devices", &devices_detail);
HTTP_RESOURCE_DEFINE(scan_res, hub_http_service, "/api/scan", &scan_detail);
HTTP_RESOURCE_DEFINE(node_res, hub_http_service, "/api/node", &node_post_detail);
HTTP_RESOURCE_DEFINE(nodes_res, hub_http_service, "/api/nodes", &nodes_get_detail);
HTTP_RESOURCE_DEFINE(co2_cal_res, hub_http_service, "/api/co2/calibrate", &co2_cal_detail);
HTTP_RESOURCE_DEFINE(calib_get_res, hub_http_service, "/api/calibration", &calib_get_detail);
HTTP_RESOURCE_DEFINE(calib_post_res, hub_http_service, "/api/calibrate", &calib_post_detail);
HTTP_RESOURCE_DEFINE(ota_open_res, hub_http_service, "/api/ota/open", &ota_open_detail);
HTTP_RESOURCE_DEFINE(nota_begin_res, hub_http_service, "/api/node-ota/begin", &nota_begin_detail);
HTTP_RESOURCE_DEFINE(nota_chunk_res, hub_http_service, "/api/node-ota/chunk", &nota_chunk_detail);
HTTP_RESOURCE_DEFINE(nota_finish_res, hub_http_service, "/api/node-ota/finish", &nota_finish_detail);
HTTP_RESOURCE_DEFINE(nota_status_res, hub_http_service, "/api/node-ota/status", &nota_status_detail);
