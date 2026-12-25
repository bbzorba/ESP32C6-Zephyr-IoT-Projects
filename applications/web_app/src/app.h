/*
 * Home Hub - shared declarations between the app modules.
 */

#ifndef APP_H_
#define APP_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/device.h>

/* --- main.c: one 10 s sampler tick drives sensors and LAN scans --- */
#define SAMPLE_PERIOD_S  10
#define SCAN_TICKS(min)  ((min) * 60 / SAMPLE_PERIOD_S)

enum status_led {
	STATUS_LED_CONNECTING,  /* blue */
	STATUS_LED_ONLINE,      /* green */
	STATUS_LED_SCANNING,    /* purple */
};

void status_led_set(enum status_led state);
/* The local page asked for the device list / current automatic scan interval */
void sampler_page_seen(void);
uint32_t sampler_scan_interval_min(void);
/* Uptime (s) of the next scheduled LAN scan */
uint32_t sampler_next_scan_at(void);

/* --- wifi.c: station mode via wifi_credentials, online state via conn_mgr --- */
int wifi_start(void);
bool wifi_is_online(void);
/* Why the hub rebooted itself ("wifi-offline", "wifi-stuck"), NULL if not by wifi.c; read once */
const char *wifi_take_reboot_note(void);
struct wifi_drop {
	uint32_t at;            /* uptime when the link was lost */
	uint32_t fails;         /* failed attempts to join since then */
	uint32_t restarts;      /* driver restarts since then */
	uint8_t reason;         /* 802.11 / driver reason of the loss, 0 = none */
	uint8_t fail_reason;    /* and of the last failed attempt */
};
/* Outages since boot, the last one, and the one before a wifi-* reboot */
const char *wifi_prev_link(void);
/* Recovery reboot: stores the history and the clock, "code" becomes the reset cause */
void hub_reboot(const char *code);
void wifi_diag_get(struct wifi_drop *now, struct wifi_drop *before, uint32_t *count);
struct net_if *wifi_iface(void);

/* --- lan_scan.c: ARP sweep of the local /24 + reverse DNS names --- */
struct lan_device {
	struct in_addr addr;
	char ip[NET_IPV4_ADDR_LEN];
	char mac[18];
	char name[32];          /* from the router's DNS, "" if unknown */
	bool online;
	bool self;
	uint32_t first_seen;    /* uptime, seconds */
	uint32_t last_seen;     /* uptime, seconds */
};

struct lan_scan_info {
	bool running;
	uint32_t last_end;      /* uptime seconds, 0 = never */
	uint32_t duration_ms;
	uint32_t progress;      /* hosts probed in the running scan */
	uint32_t total;         /* hosts to probe in the running scan */
};

/* Returns false if a scan is already running. */
bool lan_scan_request(void);
/* Copies up to max devices into out, sorted by IP. Returns the count. */
int lan_scan_snapshot(struct lan_device *out, int max, struct lan_scan_info *info);

/* --- sensors.c: readings cached by the sampler tick --- */
struct readings {
	uint32_t at;            /* uptime seconds of the sample */
	bool chip_ok;
	double chip_temp_c;
	double cpu_load_pct;    /* CPU busy share since the previous tick */
	double heap_pct;        /* system heap in use now, % */
	double heap_peak_pct;   /* system heap high-water mark since boot, % */
	uint32_t stack_min_free; /* least unused stack bytes of any thread (checked once a minute) */
	const char *stack_min_thread; /* ...and that thread's name */
	const char *stack_low;  /* the 3 tightest threads, "name:unused_bytes,..." */
	int env_state;          /* 0 ok, -ENODEV no sensor, -EAGAIN none yet */
	double temp_c;
	double humidity;
	double pressure_hpa;
	uint32_t gas_ohm;       /* BME688 gas resistance (more VOCs = lower), up to 5 min old, 0 = none */
	double raw_temp_c;      /* BME688 before the stored calibration offsets (calib.c) */
	double raw_humidity;
	double raw_pressure_hpa;
	bool scd_rht_ok;        /* SCD40 temperature/humidity valid (calibration reference) */
	double scd_temp_c;
	double scd_humidity;
	int co2_state;          /* SCD40: 0 ok, -ENODEV no sensor, -EAGAIN none yet */
	uint32_t co2_ppm;
	bool lr_online;         /* living-room-node: link up, data < CONFIG_APP_NODE_OFFLINE_S old */
	uint32_t lr_heartbeat;
	uint32_t lr_age_s;      /* seconds since its last notification */
	double lux;             /* living room light (TSL2591) */
	uint8_t lr_moist_n;     /* soil sensors reported by the node (0 = none) */
	uint8_t lr_moist[8];    /* percent 0..100, 255 = no reading */
	int32_t lr_gas_mv;      /* MQ-2 AO mV, -1 = N/A / unknown (node < 1.4.0, offline, warm-up not read) */
	bool lr_gas_alarm;
	bool lr_gas_warmup;
	int lr_rssi;            /* dBm the hub receives the node with, 0 = unknown (none in the last 2 min) */
	int8_t m7_state;        /* Drone/Rover node (i.MX): M7 1 = responding, 0 = not, -1 = no report */
	int8_t health_state;    /* ArduPilot sensor health: 1 = healthy, 0 = unhealthy, -1 = N/A */
};

void sensors_sample(void);
/* (Re)initialises a sensor driver; force also re-inits a ready one. True if
 * the sensor answers. Sampler thread only.
 */
bool sensor_probe(const struct device *dev, bool force);
/* Sampler ticks between probes for a missing sensor (30 s) */
#define SENSOR_PROBE_TICKS 3
void sensors_get(struct readings *out);

/* --- nodes.c: reports POSTed by client nodes --- */
/* Parses one report (json is modified in place). 0 or -EINVAL. */
int nodes_report(char *json, size_t len);
/* Encodes all nodes as JSON into buf. 0 or a negative error. */
int nodes_encode(char *buf, size_t len);
/* M7 and sensor health of the online node that reports "M7 online" (the
 * i.MX Drone/Rover node): 1 / 0, or -1 when not known. */
void nodes_rover_state(int8_t *m7, int8_t *health);

/* --- ota.c: MCUboot image confirmation and firmware version --- */
/* Called when the hub is online; confirms a trial image. */
void ota_online(void);
void ota_log_boot(void);
const char *ota_version(void);
bool ota_confirmed(void);
/* Why the chip last reset: "power-on", "brownout", "software", "panic", ... */
const char *ota_reset_cause(void);
/* Opens the mcumgr (UDP 1337) window for CONFIG_APP_OTA_WINDOW_S seconds */
void ota_window_open(void);
/* True while the window is open (does not extend it) / extends an open window */
bool ota_window_active(void);
void ota_window_extend(void);

/* --- node_ota.c: firmware update of the BLE node through the hub ---
 * PC -> HTTP (token, OTA window) -> hub -> mcumgr SMP over the existing BLE
 * link -> node (MCUboot test + reset, confirmed by the node once it is up).
 * The image is never stored on the hub: each chunk goes straight to the node.
 */
#define NODE_OTA_CHUNK_MAX 496  /* bytes per chunk (multiple of 16) */
#define NODE_OTA_SIZE_MAX  (1024 * 1024)
/* size of the image, its MCUboot SHA-256 (the "hash" mcumgr lists) */
int node_ota_begin(uint32_t size, const uint8_t *sha, size_t sha_len);
/* Sends the chunk at offset off; *next = offset the node expects next */
int node_ota_chunk(uint32_t off, const uint8_t *data, size_t len, uint32_t *next);
/* Marks the uploaded image for a trial boot and resets the node */
int node_ota_finish(void);
/* JSON status; while the node reboots it also checks the outcome */
int node_ota_status(char *buf, size_t len);

/* --- bl_update.c: bootloader self-update from slot 1 --- */
/* Installs a signed bootloader staged in slot 1, if there is one. */
void bl_update_check(void);
/* "none", "installed <sha>", "rejected" or "failed, retrying" */
const char *bl_update_result(void);

/* --- mqtt_pub.c: readings to the MQTT broker for the live web page --- */
/* Called on each sampler tick; the publish happens in the MQTT thread. */
void mqtt_pub_trigger(void);
/* Publishes the state right away (gas alarm), not at the next interval */
void mqtt_pub_trigger_now(void);
/* Uptime (s) of the last successful state publish, 0 = none yet. */
uint32_t mqtt_pub_last_ok(void);
/* Result of the last broker connect attempt (0 = ok, negative errno). */
int mqtt_pub_last_err(void);
/* Dropped sessions since boot, reason code of the last one (mqtt_pub.c) and its value */
void mqtt_pub_drops(uint32_t *count, int *why, int *rc);
/* Connection attempts since boot */
enum mqtt_stage { MQTT_STAGE_DNS = 1, MQTT_STAGE_CONNECT, MQTT_STAGE_CONNACK };
struct mqtt_conn_diag {
	uint32_t connects;
	uint32_t fails;
	int fail_stage;         /* enum mqtt_stage of the last failure */
	int fail_rc;
	uint32_t connack_ms;    /* wait for the last CONNACK (or until giving up) */
	uint32_t connack_max_ms;
	uint32_t addrs;         /* addresses behind the broker's name */
};
void mqtt_pub_conn_diag(struct mqtt_conn_diag *d);
/* Uptimes: last turn of the MQTT thread, last TCP+TLS connection to a broker */
uint32_t mqtt_pub_alive_at(void);
uint32_t mqtt_pub_reached_at(void);
bool mqtt_pub_connected(void);
void mqtt_pub_diag(uint32_t *v);   /* pings, pongs, last session age s, mqtt_input calls */

/* --- wallclock.c: Unix time from SNTP, for the MQTT "ts" field --- */
/* Called on each sampler tick; starts an SNTP sync when one is due. */
void wallclock_init(void);
void wallclock_keep(void);
void wallclock_tick(void);
/* Unix seconds at the given uptime (seconds); 0 until the first sync. */
uint32_t wallclock_unix(uint32_t uptime_s);

/* --- history.c: 24 h of 5-minute averages for <prefix>/history --- */
/* Adds one sample (needs the synced clock). Called on each sampler tick. */
void history_init(void);
void history_flush(void);
void history_add(const struct readings *r);
/* True when a bucket was completed or restored since the last encode. */
bool history_due(void);
/* History as one retained message per series, <prefix>/history/<key>:
 * history_encode_part() returns the length, 0 = nothing to send for this
 * part, or a negative error. history_sent() after all parts went out. */
int history_parts(void);
const char *history_part_key(int part);
int history_encode_part(int part, char *buf, size_t len);
void history_sent(void);
uint32_t history_core_mask(void);
/* Merges a retained history message (json[len] must be writable). */
void history_restore(char *json, size_t len);

/* --- scd40.c: SCD40 CO2 sensor on I2C0 --- */
/* Fills co2_ppm of r. 0 on success, -ENODEV if no sensor, -EAGAIN until the
 * first measurement is ready.
 */
int scd40_read(struct readings *r);
/* Queues a forced recalibration to target_ppm (400-2000), run on the next
 * sampler tick. The sensor must have been in that air for 3+ minutes.
 */
int scd40_calibrate(int target_ppm);
/* Last calibration result and the pressure (hPa) used for compensation. */
void scd40_status(char *buf, size_t len, int *pressure_hpa);

/* --- bme688.c: BME688 on I2C0 --- */
/* Fills the environment fields of r. 0 on success, -ENODEV if no sensor. */
int bme688_read(struct readings *r);
/* Failures since boot (/api/status "env"): err is the last error, kept after
 * recovery: -5 no answer on I2C, -11 answers but no new data, -34 nonsense
 * values, -19 never found; 0 = none.
 */
struct bme688_diag {
	int32_t err;
	uint32_t err_at;        /* uptime seconds */
	uint32_t fails;         /* failed reads */
	uint32_t recoveries;    /* times it read again after failing */
	int32_t gas_err;        /* last gas measurement, 0 = ok or none yet */
	uint32_t gas_raw;       /* its registers 0x2C, 0x2D */
};
enum { GAS_ERR_BUS = 1, GAS_ERR_VARIANT, GAS_ERR_RESTART, GAS_ERR_TIMEOUT, GAS_ERR_COLD };
void bme688_diag_get(struct bme688_diag *d);
/* Temperature, humidity and pressure with the stored calibration offsets */
void bme688_apply_calib(struct readings *r);

/* --- calib.c: stored sensor calibration (Zephyr settings/NVS) + auto routine --- */
struct calib {
	int16_t bme_t_c100;     /* BME688 offsets, added to the reading (1/100 unit) */
	int16_t bme_rh_c100;
	int16_t bme_p_c100;     /* hPa/100 */
	uint16_t scd_t_c100;    /* SCD40 temperature offset (0..20 C), valid if scd_t_set */
	bool scd_t_set;
	bool asc_set;           /* user changed the SCD40 ASC state */
	bool asc_on;
	/* Two-point (linear) BME688 mode, gains x10000; 0 = not set (gain 1).
	 * If either gain is set: T = gT*raw + dT, RH = gRH*raw + dRH, no
	 * humidity recompute for the temperature shift (see bme688_apply_calib). */
	int16_t bme_t_gain_e4;
	int16_t bme_rh_gain_e4;
};
struct calib_ref {              /* explicit references for the auto routine */
	bool have_t, have_rh, have_p;
	double t, rh, p;
};
#define CALIB_MAX_T   10.0      /* BME688 limits, explicit values */
#define CALIB_MAX_RH  20.0
#define CALIB_AUTO_MAX_T   5.0  /* ... clamp for the auto routine */
#define CALIB_AUTO_MAX_RH  15.0
#define CALIB_MAX_P   20.0
#define CALIB_GAIN_MIN 0.5      /* two-point gains (T and RH) */
#define CALIB_GAIN_MAX 1.5
#define CALIB_SCD_T_MAX 20.0

void calib_init(void);
void calib_get(struct calib *out, uint32_t *gen);
/* Validates and stores (persistent). Any NULL pointer keeps that value. */
int calib_set(const double *bme_t, const double *bme_rh, const double *bme_p,
	      const double *scd_t, const bool *asc);
/* Two-point gains for T and RH (CALIB_GAIN_MIN..MAX; 0 = back to offset-only). */
int calib_set_gains(const double *t_gain, const double *rh_gain);
int calib_reset_bme(void);
/* Starts the averaging run (5 min) against the SCD40 and/or explicit refs. */
int calib_auto_start(const struct calib_ref *ref);
/* Sampler tick: feeds the running auto calibration. */
void calib_tick(const struct readings *r);
/* Read-only JSON for GET /api/calibration. Length or negative error. */
int calib_encode(char *buf, size_t len);

#endif /* APP_H_ */
