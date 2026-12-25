/*
 * Publishes the hub's readings to an MQTT broker for the live page on
 * https://bbzorba.github.io/live (the page subscribes over WebSocket).
 *
 * Topics (all retained, so a new visitor gets the latest at once):
 *   <prefix>/state   JSON with hub, BME688 and node readings, every
 *                    CONFIG_APP_MQTT_STATE_INTERVAL_S (60 s);
 *                    "ts" is the sample time in Unix seconds (UTC), sent
 *                    once the clock is synced over SNTP (wallclock.c)
 *   <prefix>/history the last 24 h as 5-minute averages (history.c), after
 *                    each completed bucket; read back once after a restart,
 *                    before the first one is sent, so it isn't wiped
 *   <prefix>/status  "online" while connected, repeated every minute; the broker publishes the
 *                    last will "offline" if the hub drops off for longer
 *                    than 1.5x the keepalive
 *
 * Only sensor values are published. The LAN device list, IP/MAC addresses
 * and the Wi-Fi name stay on the hub's local page. The default broker is
 * public: anyone who knows the topic can read it, and could publish too.
 *
 * Publishing is triggered by the sampler tick in main.c (every 10 s), so it
 * happens in the same wake-up as the sensor reads; the state goes out on
 * the first tick at least CONFIG_APP_MQTT_STATE_INTERVAL_S after the last.
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/data/json.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/random/random.h>
#if defined(CONFIG_APP_MQTT_TLS)
#include <zephyr/net/tls_credentials.h>
#endif

#include "app.h"
#include "living_room_ble.h"

LOG_MODULE_REGISTER(mqtt_pub, LOG_LEVEL_INF);

#define TOPIC_STATE   CONFIG_APP_MQTT_TOPIC_PREFIX "/state"
#define TOPIC_STATUS  CONFIG_APP_MQTT_TOPIC_PREFIX "/status"
#define TOPIC_HISTORY CONFIG_APP_MQTT_TOPIC_PREFIX "/history"  /* up to 1.3.17: one message */
						      /* 1.3.18+: TOPIC_HISTORY/<key>, one per series */
/* Reconnect backoff: first retry after 2 s, doubling up to 30 s */
#define BACKOFF_MIN_MS  2000
#define BACKOFF_MAX_MS  30000
/* A PINGREQ the broker leaves unanswered for this long means the TCP session
 * is dead (the library only counts unacked_ping). Own extra PINGREQs and a
 * CONNECT keepalive of 30 s were tried and made the public broker drop the
 * session every 15-40 s (measured 2026-12-20): keepalive stays 60 s and the
 * library's ping is only the safety net. The real cure for a silently dead
 * TCP session is CONFIG_NET_TCP_RETRY_COUNT=6: the next state publish fails
 * after ~25 s instead of 3-5 minutes (9 retransmissions) and we reconnect.
 */
#define PING_TIMEOUT_MS 15000
/* Some servers behind the public broker's name take 6 s and more for the
 * CONNACK at times (measured 2026-12-24, TCP and TLS stay fast): wait longer,
 * and after a failure go on with the next address of the name.
 */
#define CONNACK_WAIT_MS 20000
#define BROKER_ADDRS    CONFIG_DNS_RESOLVER_AI_MAX_ENTRIES
/* "online" again every minute: after a quick replug the broker can fire the
 * old connection's last will ("offline") after our new "online"
 */
#define ONLINE_EVERY_S  60

struct hub_json {
	double chip_temp_c;
	double cpu_load_pct;
	double ram_pct;
	uint32_t uptime_s;
	const char *reset;
	int32_t rssi;           /* last: left out while unknown */
};

struct env_json {
	bool ok;
	double temp_c;
	double humidity;
	double pressure_hpa;
	bool co2_ok;
	int32_t co2_ppm;
	double gas_kohm;        /* last: left out without a value */
};

static const struct json_obj_descr hub_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct hub_json, chip_temp_c, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct hub_json, cpu_load_pct, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct hub_json, ram_pct, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct hub_json, uptime_s, JSON_TOK_UINT),
	JSON_OBJ_DESCR_PRIM(struct hub_json, reset, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct hub_json, rssi, JSON_TOK_NUMBER),
};

static const struct json_obj_descr env_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct env_json, ok, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, temp_c, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, humidity, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, pressure_hpa, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_ok, JSON_TOK_TRUE),
	JSON_OBJ_DESCR_PRIM(struct env_json, co2_ppm, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct env_json, gas_kohm, JSON_TOK_DOUBLE_FP),
};

static struct mqtt_client client;
static struct sockaddr_storage broker;
static struct zsock_pollfd fds[1];
static uint8_t rx_buf[256];
static uint8_t tx_buf[512];
/* One buffer for the state message, the history parts out and our retained
 * history parts in: used one after the other by this thread only (the event
 * handler runs inside mqtt_input() here), so they share the RAM. The largest
 * is the state message with 4 nodes; a history part is at most ~1.8 KB. */
static char payload[4 * 1400 + 512];
#define hist_buf payload
static bool connected;
/* Our own retained history is read back once after a restart. Until that is
 * finished no history part is published: its empty slots would overwrite the
 * retained values that were not read yet.
 *
 * One part at a time: with a subscription to history/+ the broker may send all
 * parts (about 13 KB) in one TLS record, more than CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN
 * takes, and the session is lost.
 */
#define RESTORE_WAIT_MS  3000   /* after the SUBACK: no retained part, e.g. an unused soilN */
#define RESTORE_CORE_MS  10000  /* the same for a series that is always published */
#define RESTORE_ACK_MS   30000  /* no SUBACK: subscribe again */
#define RESTORE_POLL_MS  200    /* read quickly while the restore runs */
static bool restored;           /* done since boot */
static bool subscribed;         /* to restore_part, in this session */
static bool sub_acked;
static bool part_here;          /* restore_part has arrived */
static int restore_part;        /* a dropped session goes on with the same one */
static int64_t restore_ms;      /* time of the subscribe, then of the SUBACK */
static uint32_t online_sent_at;
static atomic_t last_ok_s;      /* uptime of the last good state publish, 0 = none */
static int64_t state_sent_ms;   /* k_uptime_get() of the last state publish */
static bool state_sent;         /* false = publish on the next tick */

static bool legacy_cleared;     /* old single /history message deleted from the broker */

static char history_name[sizeof(TOPIC_HISTORY) + 16];
static struct mqtt_topic history_topic = {
	.topic = { .utf8 = (uint8_t *)history_name },
	.qos = MQTT_QOS_0_AT_MOST_ONCE,
};
static struct mqtt_subscription_list history_sub = { .list = &history_topic, .list_count = 1 };

static K_SEM_DEFINE(publish_sem, 0, 1);

static struct mqtt_topic will_topic = {
	.topic = { .utf8 = (uint8_t *)TOPIC_STATUS, .size = sizeof(TOPIC_STATUS) - 1 },
	.qos = MQTT_QOS_0_AT_MOST_ONCE,
};
static struct mqtt_utf8 will_message = MQTT_UTF8_LITERAL("offline");

static atomic_t last_err;
/* Why the session was dropped last (1 poll error, 2 mqtt_input, 3 mqtt_live, 4 PINGRESP timeout, 5 publish) */
static atomic_t drop_count, drop_why, drop_rc, pings, pongs, sess_age_s, sess_start_s, rx_pkts;

static void dropped(int why, int rc)
{
	atomic_inc(&drop_count);
	atomic_set(&drop_why, why);
	atomic_set(&drop_rc, rc);
	atomic_set(&sess_age_s, k_uptime_seconds() - atomic_get(&sess_start_s));
	connected = false;
}

static struct mqtt_conn_diag cdiag;  /* written by the MQTT thread only */
static atomic_t loop_s, reached_s;

void mqtt_pub_conn_diag(struct mqtt_conn_diag *d)
{
	*d = cdiag;
}

uint32_t mqtt_pub_alive_at(void)
{
	return atomic_get(&loop_s);
}

uint32_t mqtt_pub_reached_at(void)
{
	return atomic_get(&reached_s);
}

bool mqtt_pub_connected(void)
{
	return connected;
}

static int failed(enum mqtt_stage stage, int rc)
{
	cdiag.fails++;
	cdiag.fail_stage = stage;
	cdiag.fail_rc = rc;
	return rc;
}

void mqtt_pub_diag(uint32_t *v)
{
	v[0] = (uint32_t)atomic_get(&pings);
	v[1] = (uint32_t)atomic_get(&pongs);
	v[2] = (uint32_t)atomic_get(&sess_age_s);
	v[3] = (uint32_t)atomic_get(&rx_pkts);
}

void mqtt_pub_drops(uint32_t *count, int *why, int *rc)
{
	*count = (uint32_t)atomic_get(&drop_count);
	*why = (int)atomic_get(&drop_why);
	*rc = (int)atomic_get(&drop_rc);
}

int mqtt_pub_last_err(void)
{
	return (int)atomic_get(&last_err);
}

uint32_t mqtt_pub_last_ok(void)
{
	return atomic_get(&last_ok_s);
}

static atomic_t force_state;

void mqtt_pub_trigger_now(void)
{
	atomic_set(&force_state, 1);
	k_sem_give(&publish_sem);
}

void mqtt_pub_trigger(void)
{
	k_sem_give(&publish_sem);
}

static void evt_handler(struct mqtt_client *c, const struct mqtt_evt *evt)
{
	switch (evt->type) {
	case MQTT_EVT_CONNACK:
		connected = evt->result == 0;
		if (!connected) {
			LOG_ERR("Broker refused connection (%d)", evt->result);
		}
		break;
	case MQTT_EVT_PINGRESP:
		atomic_inc(&pongs);
		break;
	case MQTT_EVT_DISCONNECT:
		connected = false;
		break;
	case MQTT_EVT_SUBACK:
		sub_acked = true;
		restore_ms = k_uptime_get();
		break;
	case MQTT_EVT_PUBLISH: {
		/* Only our own retained history parts are subscribed, one by one */
		const struct mqtt_utf8 *t = &evt->param.publish.message.topic.topic;
		size_t len = evt->param.publish.message.payload.len;

		if (len < sizeof(hist_buf) &&
		    mqtt_readall_publish_payload(c, (uint8_t *)hist_buf, len) == 0) {
			if (!restored) {
				history_restore(hist_buf, len);
				part_here = part_here || (t->size == strlen(history_name) &&
							  memcmp(t->utf8, history_name, t->size) == 0);
			}
		} else {
			/* Too big for us: read and drop it so the stream stays in sync */
			while (len > 0) {
				size_t n = MIN(len, sizeof(payload));

				if (mqtt_readall_publish_payload(c, (uint8_t *)payload, n) != 0) {
					break;
				}
				len -= n;
			}
		}
		break;
	}
	default:
		break;
	}
}

static int publish(const char *topic, const char *data, size_t len)
{
	struct mqtt_publish_param p = {
		.message.topic.topic = { .utf8 = (uint8_t *)topic, .size = strlen(topic) },
		.message.topic.qos = MQTT_QOS_0_AT_MOST_ONCE,
		.message.payload = { .data = (uint8_t *)data, .len = len },
		.message_id = sys_rand16_get(),
		.retain_flag = 1,
	};

	return mqtt_publish(&client, &p);
}

static void restore_subscribe(void)
{
	history_topic.topic.size = snprintf(history_name, sizeof(history_name), "%s/%s", TOPIC_HISTORY,
					    history_part_key(restore_part));
	history_sub.message_id = sys_rand16_get();
	restore_ms = k_uptime_get();
	part_here = false;
	sub_acked = false;
	subscribed = mqtt_subscribe(&client, &history_sub) == 0;
}

/* Every loop turn while connected: goes on to the next part when this one is
 * here or doesn't exist (normal for a new or unused series).
 */
static void restore_step(void)
{
	bool core = history_core_mask() & BIT(restore_part);
	int64_t waited = k_uptime_get() - restore_ms;

	if (restored) {
		return;
	}
	if (!subscribed || (!sub_acked && !part_here)) {
		if (waited >= RESTORE_ACK_MS) {
			restore_subscribe();
		}
		return;
	}
	if (!part_here && waited < (core ? RESTORE_CORE_MS : RESTORE_WAIT_MS)) {
		return;
	}
	history_sub.message_id = sys_rand16_get();
	(void)mqtt_unsubscribe(&client, &history_sub);
	if (++restore_part < history_parts()) {
		restore_subscribe();
	} else {
		restored = true;
		LOG_INF("History restore finished");
	}
}

/* The addresses of the broker's name, used one after the other: a new DNS query
 * only when all of them failed, or after a session.
 */
static struct sockaddr_in addrs[BROKER_ADDRS];
static int naddrs, next_addr;

static int resolve_broker(void)
{
	struct zsock_addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
	struct zsock_addrinfo *res;
	char port[8];
	int ret;

	snprintf(port, sizeof(port), "%d", CONFIG_APP_MQTT_BROKER_PORT);
	ret = zsock_getaddrinfo(CONFIG_APP_MQTT_BROKER, port, &hints, &res);
	if (ret) {
		return -EHOSTUNREACH;
	}
	naddrs = 0;
	next_addr = 0;
	for (struct zsock_addrinfo *ai = res; ai != NULL && naddrs < BROKER_ADDRS; ai = ai->ai_next) {
		if (ai->ai_family == AF_INET) {
			memcpy(&addrs[naddrs++], ai->ai_addr, sizeof(addrs[0]));
		}
	}
	zsock_freeaddrinfo(res);
	return naddrs > 0 ? 0 : -EHOSTUNREACH;
}

#if defined(CONFIG_APP_MQTT_TLS)
#define MQTT_CA_TAG 0x4d51 /* "MQ" */
static const uint8_t mqtt_ca[] = {
#include "mqtt_ca.der.inc"
};
static const sec_tag_t mqtt_sec_tags[] = { MQTT_CA_TAG };

static int tls_setup(void)
{
	static bool done;
	int ret;

	if (done) {
		return 0;
	}
	ret = tls_credential_add(MQTT_CA_TAG, TLS_CREDENTIAL_CA_CERTIFICATE,
				 mqtt_ca, sizeof(mqtt_ca));
	if (ret && ret != -EEXIST) {
		LOG_ERR("Cannot load MQTT CA (%d)", ret);
		return ret;
	}
	done = true;
	return 0;
}
#endif

static int broker_connect(void)
{
	static char client_id[24];
	int64_t t0;
	int ret;

	if (next_addr >= naddrs) {
		ret = resolve_broker();
		if (ret) {
			LOG_WRN("Cannot resolve %s", CONFIG_APP_MQTT_BROKER);
			return failed(MQTT_STAGE_DNS, ret);
		}
	}
	memcpy(&broker, &addrs[next_addr++], sizeof(addrs[0]));
	cdiag.addrs = naddrs;

	mqtt_client_init(&client);
	snprintf(client_id, sizeof(client_id), "home-hub-%08x", sys_rand32_get());
	client.broker = &broker;
	client.evt_cb = evt_handler;
	client.client_id = (struct mqtt_utf8){ .utf8 = (uint8_t *)client_id,
					       .size = strlen(client_id) };
	client.protocol_version = MQTT_VERSION_3_1_1;
if (sizeof(CONFIG_APP_MQTT_USER) > 1) {
	static struct mqtt_utf8 mq_user = { .utf8 = (const uint8_t *)CONFIG_APP_MQTT_USER,
					    .size = sizeof(CONFIG_APP_MQTT_USER) - 1 };
	static struct mqtt_utf8 mq_pass = { .utf8 = (const uint8_t *)CONFIG_APP_MQTT_PASSWORD,
					    .size = sizeof(CONFIG_APP_MQTT_PASSWORD) - 1 };

	client.user_name = &mq_user;
	client.password = &mq_pass;
}
	client.will_topic = &will_topic;
	client.will_message = &will_message;
	client.will_retain = 1;
	client.rx_buf = rx_buf;
	client.rx_buf_size = sizeof(rx_buf);
	client.tx_buf = tx_buf;
	client.tx_buf_size = sizeof(tx_buf);
#if defined(CONFIG_APP_MQTT_TLS)
	ret = tls_setup();
	if (ret) {
		return ret;
	}
	client.transport.type = MQTT_TRANSPORT_SECURE;
	client.transport.tls.config = (struct mqtt_sec_config){
		.peer_verify = TLS_PEER_VERIFY_REQUIRED,
		.sec_tag_list = mqtt_sec_tags,
		.sec_tag_count = ARRAY_SIZE(mqtt_sec_tags),
		.hostname = CONFIG_APP_MQTT_BROKER,
	};
#else
	client.transport.type = MQTT_TRANSPORT_NON_SECURE;
#endif

	ret = mqtt_connect(&client);
	if (ret) {
		LOG_WRN("mqtt_connect failed (%d)", ret);
		return failed(MQTT_STAGE_CONNECT, ret);
	}

#if defined(CONFIG_APP_MQTT_TLS)
	fds[0].fd = client.transport.tls.sock;
#else
	fds[0].fd = client.transport.tcp.sock;
#endif
	fds[0].events = ZSOCK_POLLIN;
	atomic_set(&reached_s, k_uptime_seconds());
	t0 = k_uptime_get();
	ret = 0;
	while (!connected && ret == 0 && wifi_is_online() && k_uptime_get() - t0 < CONNACK_WAIT_MS) {
		if (zsock_poll(fds, 1, 1000) > 0) {
			ret = mqtt_input(&client);
			ret = ret == -EAGAIN ? 0 : ret ?: connected ? 0 : -ECONNREFUSED;
		}
	}
	cdiag.connack_ms = (uint32_t)(k_uptime_get() - t0);
	if (!connected) {
		mqtt_abort(&client);
		return failed(MQTT_STAGE_CONNACK, ret ?: -ETIMEDOUT);
	}
	cdiag.connects++;
	cdiag.connack_max_ms = MAX(cdiag.connack_max_ms, cdiag.connack_ms);
	next_addr = naddrs; /* resolve again for the next session */

	LOG_INF("Connected to %s, publishing to %s", CONFIG_APP_MQTT_BROKER, TOPIC_STATE);
	ret = publish(TOPIC_STATUS, "online", 6);
	online_sent_at = k_uptime_seconds();
	subscribed = false;
	if (ret == 0 && !restored) {
		restore_subscribe();
	}
	return ret;
}

static int publish_state(void)
{
	struct net_if *iface = wifi_iface();
	struct wifi_iface_status wst = { 0 };
	struct readings r;
	struct hub_json hub;
	struct env_json env;
	char hub_buf[192], env_buf[224], moist_buf[48];
	uint32_t ts;
	size_t len;
	int ret;

	sensors_get(&r);
	{
		/* gas: live values, so an alarm-triggered publish carries the alarm */
		struct lr_status lr;

		lr_ble_get(&lr);
		r.lr_gas_mv = (r.lr_online && lr.gas_valid) ? lr.gas_mv : -1;
		r.lr_gas_alarm = r.lr_online && lr.gas_valid && lr.gas_alarm;
		r.lr_gas_warmup = r.lr_online && lr.gas_valid && lr.gas_warmup;
	}
	if (iface != NULL) {
		(void)net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &wst, sizeof(wst));
	}

	hub = (struct hub_json){
		.chip_temp_c = r.chip_temp_c,
		.cpu_load_pct = r.cpu_load_pct,
		.ram_pct = r.heap_pct,
		.uptime_s = k_uptime_seconds(),
		.rssi = wst.rssi,
		.reset = ota_reset_cause(),
	};
	env = (struct env_json){
		.ok = r.env_state == 0,
		.temp_c = r.temp_c,
		.humidity = r.humidity,
		.pressure_hpa = r.pressure_hpa,
		.co2_ok = r.co2_state == 0,
		.co2_ppm = r.co2_state == 0 ? (int32_t)r.co2_ppm : 0,
		.gas_kohm = r.gas_ohm / 1000.0,
	};

	ret = json_obj_encode_buf(hub_descr, ARRAY_SIZE(hub_descr) - (hub.rssi < 0 ? 0 : 1), &hub,
				  hub_buf, sizeof(hub_buf));
	ret = ret ?: json_obj_encode_buf(env_descr, ARRAY_SIZE(env_descr) - (env.ok && r.gas_ohm != 0 ? 0 : 1), &env, env_buf,
					 sizeof(env_buf));
	if (ret) {
		return ret;
	}

	/* soil moisture percent per sensor, -1 = no reading; empty when offline */
	moist_buf[0] = '\0';
	if (r.lr_online) {
		size_t mo = 0;

		for (int i = 0; i < r.lr_moist_n && mo < sizeof(moist_buf) - 6; i++) {
			mo += snprintf(moist_buf + mo, sizeof(moist_buf) - mo, "%s%d", i ? "," : "",
				       r.lr_moist[i] <= 100 ? r.lr_moist[i] : -1);
		}
	}

	/* {"ts":..,"hub":{...},"env":{...},"living_room":{...},"nodes":{"now":..,"nodes":[...]}}
	 * "ts": when the readings were taken, left out until the clock is synced
	 */
	ts = wallclock_unix(r.at);
	len = 0;
	if (ts != 0) {
		len = snprintf(payload, sizeof(payload), "{\"ts\":%u,", (unsigned int)ts);
	} else {
		payload[len++] = '{';
	}
	len += snprintf(payload + len, sizeof(payload) - len,
			"\"hub\":%s,\"env\":%s,\"living_room\":{\"online\":%s,\"lux\":%.1f,"
			"\"moisture\":[%s],\"gas_mv\":%d,\"gas_alarm\":%s,\"gas_warmup\":%s,"
			"\"age_s\":%u,\"rssi\":%d},\"nodes\":",
			hub_buf, env_buf, r.lr_online ? "true" : "false", r.lr_online ? r.lux : 0.0,
			moist_buf, (int)r.lr_gas_mv, r.lr_gas_alarm ? "true" : "false",
			r.lr_gas_warmup ? "true" : "false", (unsigned int)r.lr_age_s, r.lr_rssi);
	ret = nodes_encode(payload + len, sizeof(payload) - len - 1);
	if (ret) {
		return ret;
	}
	len += strlen(payload + len);
	payload[len++] = '}';
	payload[len] = '\0';

	return publish(TOPIC_STATE, payload, len);
}

/* Half a tick of slack so timer jitter can't push a publish to the next tick */
#define SLACK_MS (SAMPLE_PERIOD_S * 500)

static bool state_due(void)
{
	return atomic_cas(&force_state, 1, 0) || !state_sent ||
	       k_uptime_get() - state_sent_ms >= CONFIG_APP_MQTT_STATE_INTERVAL_S * 1000LL - SLACK_MS;
}

static void mqtt_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int backoff_ms = BACKOFF_MIN_MS;
	int64_t ping_sent_ms = 0;

	while (true) {
		int ret;

		atomic_set(&loop_s, k_uptime_seconds());
		if (!connected) {
			if (!wifi_is_online()) {
				atomic_set(&last_err, -ENETDOWN);
				k_sleep(K_SECONDS(1));
				continue;
			}
			ret = broker_connect();
			atomic_set(&last_err, ret);
			if (ret != 0 && next_addr < naddrs) {
				k_sleep(K_MSEC(BACKOFF_MIN_MS)); /* the next address */
				continue;
			}
			if (ret != 0) {
				LOG_WRN("MQTT connect failed (%d), retry in %d s", ret, backoff_ms / 1000);
				k_sleep(K_MSEC(backoff_ms));
				backoff_ms = MIN(backoff_ms * 2, BACKOFF_MAX_MS);
				continue;
			}
			backoff_ms = BACKOFF_MIN_MS;
			atomic_set(&sess_start_s, k_uptime_seconds());
			ping_sent_ms = 0;
			state_sent = false;
		} else {
			int left = MAX(mqtt_keepalive_time_left(&client), 0);

			if (client.unacked_ping > 0) {
				left = MIN(left, 1000);   /* watch the PINGRESP deadline */
			}
			if (!restored) {
				left = MIN(left, RESTORE_POLL_MS);
			}
			ret = k_sem_take(&publish_sem, K_MSEC(left));
			if (ret == 0 && state_due()) {
				ret = publish_state();
				if (ret == 0) {
					atomic_set(&last_ok_s, k_uptime_seconds());
					state_sent_ms = k_uptime_get();
					state_sent = true;
				}
				if (ret == 0 && (k_uptime_get() - online_sent_at * 1000LL + SLACK_MS) >=
							ONLINE_EVERY_S * 1000LL) {
					ret = publish(TOPIC_STATUS, "online", 6);
					online_sent_at = k_uptime_seconds();
				}
				if (ret) {
					LOG_WRN("Publish failed (%d)", ret);
					if (ret == -ENOTCONN || ret == -ECONNRESET || ret == -EPIPE ||
					    ret == -ECONNABORTED || ret == -EIO || ret == -ETIMEDOUT) {
						dropped(5, ret);
					}
				} else if (restored && history_due()) {
					/* A 5-minute bucket is complete: one message per series */
					char topic[sizeof(TOPIC_HISTORY) + 16];

					for (int i = 0; i < history_parts() && ret == 0; i++) {
						int n = history_encode_part(i, hist_buf, sizeof(hist_buf));

						snprintf(topic, sizeof(topic), "%s/%s", TOPIC_HISTORY,
							 history_part_key(i));
						ret = n > 0 ? publish(topic, hist_buf, n) : (n == 0 ? 0 : n);
					}
					if (ret == 0 && !legacy_cleared) {
						/* empty retained message = delete the old single history */
						ret = publish(TOPIC_HISTORY, "", 0);
						legacy_cleared = ret == 0;
					}
					if (ret) {
						LOG_WRN("History publish failed (%d)", ret);
					} else {
						history_sent();
					}
				}
			}
		}

		/* Handle PINGRESP/DISCONNECT, send PINGREQ when due */
		/* Drain everything the broker sent. One packet per loop turn took one
		 * sleep each: up to 12 retained history parts after a connect (and the
		 * PINGRESP queued behind them) sat unread for minutes, and the broker
		 * dropped the slow consumer. */
		for (int n = 0; n < 32 && connected && zsock_poll(fds, 1, 0) > 0; n++) {
			int irc;

			if (fds[0].revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL)) {
				int err = 0;
				socklen_t len = sizeof(err);

				/* the errno behind it, else the poll events */
				(void)zsock_getsockopt(fds[0].fd, SOL_SOCKET, SO_ERROR, &err, &len);
				dropped(1, err ? err : fds[0].revents);
				break;
			}
			irc = mqtt_input(&client);
			atomic_inc(&rx_pkts);
			if (irc == -EAGAIN) {
				break;
			}
			if (irc != 0) {
				dropped(2, irc);
			}
		}
		if (connected) {
			restore_step();
			ret = mqtt_live(&client);
			if (ret == 0) {
				atomic_inc(&pings);
				ping_sent_ms = k_uptime_get();
			} else if (ret != -EAGAIN) {
				dropped(3, ret);
			}
			if (client.unacked_ping <= 0) {
				ping_sent_ms = 0;
			} else if (ping_sent_ms != 0 && k_uptime_get() - ping_sent_ms > PING_TIMEOUT_MS) {
				LOG_WRN("No PINGRESP for %d s, session is dead", PING_TIMEOUT_MS / 1000);
				dropped(4, client.unacked_ping);
			}
		}
		if (!connected) {
			LOG_WRN("Broker connection lost, reconnecting");
			mqtt_abort(&client);
		}
	}
}

K_THREAD_DEFINE(mqtt_tid, IS_ENABLED(CONFIG_APP_MQTT_TLS) ? 4608 : 3072, mqtt_thread, NULL, NULL, NULL,
		K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
