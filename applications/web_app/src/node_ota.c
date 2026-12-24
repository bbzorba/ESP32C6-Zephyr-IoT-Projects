/*
 * Firmware update of the BLE node (nRF54L15) relayed by the hub.
 *
 *   PC --HTTP (X-Hub-Token, OTA window)--> hub --mcumgr SMP over BLE--> node
 *
 * The hub reuses its sensor link to the node (passkey-authenticated, see
 * living_room_ble.c) and speaks the node's mcumgr SMP characteristic with a
 * minimal client: image upload, image state read/test and os reset. Each
 * chunk the PC posts goes straight to the node and is acknowledged by the
 * node before the HTTP reply, so the image is never held on the hub (one
 * chunk buffer) and the PC's progress equals the node's.
 *
 * Sequence (web_api.c: POST /api/node-ota/begin | chunk | finish, GET status):
 *   begin   checks the node runs a confirmed image, link params -> fast
 *   chunk   upload at offset, strictly sequential, bounds-checked
 *   finish  checks slot 1 holds the uploaded image, marks it for a trial
 *           boot (no confirm) and resets the node. The node confirms the
 *           trial image itself once its BLE is up; MCUboot reverts it at the
 *           next reset otherwise. status then waits for the node to return and
 *           reads back "slot 0 = new image, confirmed".
 * Nothing here is reachable without the OTA window and the API token.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zcbor_common.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include "app.h"
#include "living_room_ble.h"

LOG_MODULE_REGISTER(node_ota, LOG_LEVEL_INF);

/* mcumgr's image "hash": SHA-256, or SHA-384/512 for ED25519/ECDSA-P384 images */
#define HASH_MAX 64

#define SMP_OP_READ     0
#define SMP_OP_WRITE    2
#define SMP_GRP_OS      0
#define SMP_GRP_IMG     1
#define SMP_ID_OS_RESET 5
#define SMP_ID_IMG_STATE 0
#define SMP_ID_IMG_UPLOAD 1

#define TO_UPLOAD_MS 8000   /* first chunk: the node erases the slot */
#define TO_CMD_MS    5000
#define BACK_MIN_S   8      /* node needs this long to go down and boot */
#define BACK_MAX_S   420    /* trial boot + reconnect + confirm, with margin */

enum nstate { N_IDLE, N_UPLOAD, N_REBOOT, N_DONE, N_FAILED };
static const char *const state_name[] = { "idle", "uploading", "rebooting", "done", "failed" };

struct slot {
	bool present;
	bool confirmed, pending, active;
	char ver[24];
	uint8_t hash[HASH_MAX];
	size_t hash_len;        /* 0 = none */
};

struct rsp {
	int rc;
	bool have_off;
	uint32_t off;
	struct slot slot[2];
};

static struct {
	enum nstate state;
	uint32_t size, off;
	uint8_t sha[HASH_MAX];
	size_t sha_len;
	int err;                /* last error (negative errno) */
	int64_t reset_ms;
	uint16_t mtu;
	char old_fw[24];
	char new_fw[24];
} s;

/* SMP frame in/out; the largest request is the upload chunk */
static uint8_t txb[8 + 48 + NODE_OTA_CHUNK_MAX];
static uint8_t rxb[512];
static uint8_t seq;
static K_MUTEX_DEFINE(lock);
static struct k_work_delayable idle_work;

/* ---------------------------------------------------------------- CBOR */

static bool key_is(const struct zcbor_string *k, const char *name)
{
	return k->len == strlen(name) && memcmp(k->value, name, k->len) == 0;
}

static void copy_ver(char *dst, size_t n, const struct zcbor_string *v)
{
	size_t j = 0;

	for (size_t i = 0; i < v->len && j + 1 < n; i++) {
		char c = (char)v->value[i];

		/* printable, JSON-safe subset */
		dst[j++] = ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
			    (c >= 'a' && c <= 'z') || c == '.' || c == '+' || c == '-') ? c : '?';
	}
	dst[j] = '\0';
}

static bool decode_image(zcbor_state_t *zs, struct rsp *r)
{
	struct zcbor_string k, v;
	struct slot tmp = { 0 };
	uint32_t slot_no = 99;

	if (!zcbor_map_start_decode(zs)) {
		return false;
	}
	while (!zcbor_array_at_end(zs)) {
		if (!zcbor_tstr_decode(zs, &k)) {
			return false;
		}
		if (key_is(&k, "slot")) {
			if (!zcbor_uint32_decode(zs, &slot_no)) {
				return false;
			}
		} else if (key_is(&k, "version")) {
			if (!zcbor_tstr_decode(zs, &v)) {
				return false;
			}
			copy_ver(tmp.ver, sizeof(tmp.ver), &v);
		} else if (key_is(&k, "hash")) {
			if (!zcbor_bstr_decode(zs, &v)) {
				return false;
			}
			if (v.len == 32 || v.len == 48 || v.len == 64) {
				memcpy(tmp.hash, v.value, v.len);
				tmp.hash_len = v.len;
			}
		} else if (key_is(&k, "confirmed")) {
			if (!zcbor_bool_decode(zs, &tmp.confirmed)) {
				return false;
			}
		} else if (key_is(&k, "pending")) {
			if (!zcbor_bool_decode(zs, &tmp.pending)) {
				return false;
			}
		} else if (key_is(&k, "active")) {
			if (!zcbor_bool_decode(zs, &tmp.active)) {
				return false;
			}
		} else if (!zcbor_any_skip(zs, NULL)) {
			return false;
		}
	}
	if (!zcbor_map_end_decode(zs)) {
		return false;
	}
	if (slot_no < 2) {
		tmp.present = true;
		r->slot[slot_no] = tmp;
	}
	return true;
}

static int decode_rsp(const uint8_t *p, size_t n, struct rsp *r)
{
	ZCBOR_STATE_D(zs, 5, p, n, 1, 0);
	struct zcbor_string k;

	memset(r, 0, sizeof(*r));
	if (!zcbor_map_start_decode(zs)) {
		return -EBADMSG;
	}
	while (!zcbor_array_at_end(zs)) {
		if (!zcbor_tstr_decode(zs, &k)) {
			return -EBADMSG;
		}
		if (key_is(&k, "rc")) {
			int32_t v;

			if (!zcbor_int32_decode(zs, &v)) {
				return -EBADMSG;
			}
			r->rc = v;
		} else if (key_is(&k, "off")) {
			if (!zcbor_uint32_decode(zs, &r->off)) {
				return -EBADMSG;
			}
			r->have_off = true;
		} else if (key_is(&k, "err")) {
			/* {"group": g, "rc": n} */
			struct zcbor_string ek;
			uint32_t v;

			if (!zcbor_map_start_decode(zs)) {
				return -EBADMSG;
			}
			while (!zcbor_array_at_end(zs)) {
				if (!zcbor_tstr_decode(zs, &ek)) {
					return -EBADMSG;
				}
				if (key_is(&ek, "rc") && zcbor_uint32_decode(zs, &v)) {
					r->rc = v ? (int)v : -1;
				} else if (!key_is(&ek, "rc") && !zcbor_any_skip(zs, NULL)) {
					return -EBADMSG;
				}
			}
			if (!zcbor_map_end_decode(zs)) {
				return -EBADMSG;
			}
		} else if (key_is(&k, "images")) {
			if (!zcbor_list_start_decode(zs)) {
				return -EBADMSG;
			}
			while (!zcbor_array_at_end(zs)) {
				if (!decode_image(zs, r)) {
					return -EBADMSG;
				}
			}
			if (!zcbor_list_end_decode(zs)) {
				return -EBADMSG;
			}
		} else if (!zcbor_any_skip(zs, NULL)) {
			return -EBADMSG;
		}
	}
	return zcbor_map_end_decode(zs) ? 0 : -EBADMSG;
}

/* ---------------------------------------------------------------- SMP */

/* Payload already encoded at txb + 8 (plen bytes) */
static int smp_call(uint8_t op, uint16_t group, uint8_t id, size_t plen, int timeout_ms,
		    struct rsp *r)
{
	size_t rlen = 0;
	int err;

	txb[0] = op;
	txb[1] = 0;
	sys_put_be16(plen, &txb[2]);
	sys_put_be16(group, &txb[4]);
	txb[6] = ++seq;
	txb[7] = id;

	err = lr_ble_smp_xfer(txb, 8 + plen, rxb, sizeof(rxb), &rlen, timeout_ms);
	if (err) {
		return err;
	}
	if (rlen < 8 || rxb[0] != op + 1 || sys_get_be16(&rxb[4]) != group || rxb[7] != id ||
	    rlen != 8 + (size_t)sys_get_be16(&rxb[2])) {
		return -EBADMSG;
	}
	err = decode_rsp(rxb + 8, rlen - 8, r);
	if (err) {
		return err;
	}
	return r->rc ? -EPROTO : 0;
}

static int img_state_read(struct rsp *r)
{
	ZCBOR_STATE_E(es, 1, txb + 8, sizeof(txb) - 8, 1);

	if (!zcbor_map_start_encode(es, 0) || !zcbor_map_end_encode(es, 0)) {
		return -ENOMEM;
	}
	return smp_call(SMP_OP_READ, SMP_GRP_IMG, SMP_ID_IMG_STATE, es->payload - (txb + 8),
			TO_CMD_MS, r);
}

static int img_state_test(const uint8_t *hash, size_t hash_len)
{
	ZCBOR_STATE_E(es, 1, txb + 8, sizeof(txb) - 8, 1);
	struct rsp r;

	if (!zcbor_map_start_encode(es, 2) || !zcbor_tstr_put_lit(es, "hash") ||
	    !zcbor_bstr_encode_ptr(es, (const char *)hash, hash_len) ||
	    !zcbor_tstr_put_lit(es, "confirm") || !zcbor_bool_put(es, false) ||
	    !zcbor_map_end_encode(es, 2)) {
		return -ENOMEM;
	}
	return smp_call(SMP_OP_WRITE, SMP_GRP_IMG, SMP_ID_IMG_STATE, es->payload - (txb + 8),
			TO_CMD_MS, &r);
}

static void node_reset(void)
{
	ZCBOR_STATE_E(es, 1, txb + 8, sizeof(txb) - 8, 1);
	struct rsp r;

	if (zcbor_map_start_encode(es, 0) && zcbor_map_end_encode(es, 0)) {
		/* the node may reset before it answers: no answer is fine */
		(void)smp_call(SMP_OP_WRITE, SMP_GRP_OS, SMP_ID_OS_RESET,
			       es->payload - (txb + 8), 2000, &r);
	}
}

static int img_upload(uint32_t off, const uint8_t *data, size_t len, uint32_t *node_off)
{
	ZCBOR_STATE_E(es, 1, txb + 8, sizeof(txb) - 8, 1);
	struct rsp r;
	int err;

	if (!zcbor_map_start_encode(es, 3) ||
	    (off == 0 && (!zcbor_tstr_put_lit(es, "len") || !zcbor_uint32_put(es, s.size))) ||
	    !zcbor_tstr_put_lit(es, "off") || !zcbor_uint32_put(es, off) ||
	    !zcbor_tstr_put_lit(es, "data") ||
	    !zcbor_bstr_encode_ptr(es, (const char *)data, len) || !zcbor_map_end_encode(es, 3)) {
		return -ENOMEM;
	}
	err = smp_call(SMP_OP_WRITE, SMP_GRP_IMG, SMP_ID_IMG_UPLOAD, es->payload - (txb + 8),
		       off == 0 ? TO_UPLOAD_MS : TO_CMD_MS, &r);
	if (err == 0 || (err == -EPROTO && r.have_off)) {
		*node_off = r.have_off ? r.off : off + len;
	}
	return err;
}

/* ---------------------------------------------------------------- state */

/* The sensor link may drop and come back during an update (weak signal): wait
 * for it, subscribe to the SMP notifications again and restore the fast
 * parameters. The node keeps its upload offset, so the transfer resumes.
 */
static int ensure_link(void)
{
	static uint32_t gen;

	for (int i = 0; i < 60 && !lr_ble_smp_available(); i++) {
		k_sleep(K_MSEC(500));
	}
	if (!lr_ble_smp_available() || lr_ble_smp_open(&s.mtu)) {
		return -ENOTCONN;
	}
	if (gen != lr_ble_conn_gen()) {
		gen = lr_ble_conn_gen();
		(void)lr_ble_set_fast(true);
	}
	return 0;
}

static void fail(int err)
{
	s.state = N_FAILED;
	s.err = err;
	k_work_cancel_delayable(&idle_work);
	(void)lr_ble_set_fast(false);
	(void)lr_ble_auth_enable(false, 0);
	LOG_WRN("node update failed (%d)", err);
}

static void idle_fn(struct k_work *w)
{
	if (k_mutex_lock(&lock, K_NO_WAIT) != 0) {
		k_work_reschedule(&idle_work, K_SECONDS(2)); /* a transfer is in progress */
		return;
	}
	if (s.state == N_UPLOAD) {
		fail(-ETIMEDOUT);
	}
	k_mutex_unlock(&lock);
}

static void touch(void)
{
	ota_window_extend();
	k_work_reschedule(&idle_work, K_SECONDS(CONFIG_APP_NODE_OTA_IDLE_S));
}

int node_ota_begin(uint32_t size, const uint8_t *sha, size_t sha_len)
{
	struct rsp r;
	int err;

	if ((sha_len != 32 && sha_len != 48 && sha_len != 64) || size < 4096 || size > NODE_OTA_SIZE_MAX) {
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	if (s.state == N_REBOOT) {
		k_mutex_unlock(&lock);
		return -EBUSY;  /* check_back() still needs the passkey link */
	}
	err = lr_ble_auth_enable(true, 45);
	if (err == -ETIMEDOUT) {
		err = -ENOTCONN; /* node not in range / passkey rejected */
	}
	if (err) {
		goto out;
	}
	/* Fast link first: at the sensor link's 500 ms interval / latency 3 the
	 * GATT setup alone takes longer than the timeouts. The update needs a few
	 * connection events to take effect.
	 */
	(void)lr_ble_set_fast(true);
	for (int i = 0; i < 48; i++) {
		uint16_t ci, lat, to;
		int pe;

		if (lr_ble_link_info(&ci, &lat, &to, &pe) == 0 && ci <= 80 && lat == 0) {
			break;
		}
		k_sleep(K_MSEC(250));
	}
	err = lr_ble_smp_open(&s.mtu);
	if (err == 0) {
		err = img_state_read(&r);
	}
	if (err) {
		goto out;
	}
	if (!r.slot[0].present || !r.slot[0].confirmed) {
		err = -EBUSY;   /* node is on a trial image */
		goto out;
	}
	if (r.slot[0].hash_len == sha_len && memcmp(r.slot[0].hash, sha, sha_len) == 0) {
		err = -EALREADY; /* node already runs this image */
		goto out;
	}
	memcpy(s.sha, sha, sha_len);
	s.sha_len = sha_len;
	s.size = size;
	s.off = 0;
	s.err = 0;
	s.new_fw[0] = '\0';
	strncpy(s.old_fw, r.slot[0].ver, sizeof(s.old_fw) - 1);
	s.old_fw[sizeof(s.old_fw) - 1] = '\0';
	s.state = N_UPLOAD;
	(void)lr_ble_set_fast(true);
	touch();
	LOG_INF("node update: %u bytes, node runs %s, MTU %u", size, s.old_fw, s.mtu);
	err = 0;
out:
	if (err && s.state != N_UPLOAD) {
		/* Refused or failed: back to the normal sensor link. An upload
		 * that is still open keeps the fast link until it ends (fail()).
		 */
		(void)lr_ble_set_fast(false);
		(void)lr_ble_auth_enable(false, 0);
	}
	k_mutex_unlock(&lock);
	return err;
}

int node_ota_chunk(uint32_t off, const uint8_t *data, size_t len, uint32_t *next)
{
	uint32_t n_off = 0;
	int err;

	k_mutex_lock(&lock, K_FOREVER);
	*next = s.off;
	if (s.state != N_UPLOAD) {
		err = -EBUSY;
		goto out;
	}
	if (len == 0 || len > NODE_OTA_CHUNK_MAX || off > s.size || len > s.size - off ||
	    (off + len < s.size && (len % 16) != 0)) {
		err = -EINVAL;
		goto out;
	}
	if (off != s.off) {
		err = -ESPIPE;  /* PC resumes from *next */
		goto out;
	}
	err = ensure_link();
	if (err == 0) {
		err = img_upload(off, data, len, &n_off);
	}
	if (err == 0 || n_off) {
		/* the node's offset is the truth; never beyond the image */
		s.off = n_off <= s.size ? n_off : s.off;
		*next = s.off;
	}
	if (err == 0 && n_off != off + len) {
		err = -ESPIPE;
	}
	if (err == 0 || err == -ESPIPE) {
		touch();
	}
out:
	k_mutex_unlock(&lock);
	return err;
}

int node_ota_finish(void)
{
	struct rsp r;
	int err;

	k_mutex_lock(&lock, K_FOREVER);
	if (s.state != N_UPLOAD || s.off != s.size) {
		err = -EBUSY;
		goto out;
	}
	err = ensure_link();
	if (err == 0) {
		err = img_state_read(&r);
	}
	if (err) {
		goto out;
	}
	if (!r.slot[1].present || r.slot[1].hash_len != s.sha_len ||
	    memcmp(r.slot[1].hash, s.sha, s.sha_len) != 0) {
		err = -EBADMSG; /* what the node stored is not the announced image */
		fail(err);
		goto out;
	}
	err = img_state_test(s.sha, s.sha_len);
	if (err) {
		fail(err);
		goto out;
	}
	LOG_INF("node update: image marked for test, resetting the node");
	s.state = N_REBOOT;
	s.reset_ms = k_uptime_get();
	s.new_fw[0] = '\0';
	k_work_cancel_delayable(&idle_work);
	(void)lr_ble_set_fast(false);
	node_reset();
	ota_window_extend();
	err = 0;
out:
	k_mutex_unlock(&lock);
	return err;
}

/* Waiting for the node: slot 0 must become the new image, confirmed */
static void check_back(void)
{
	int64_t age_s = (k_uptime_get() - s.reset_ms) / 1000;
	struct rsp r;

	if (age_s > BACK_MAX_S) {
		fail(-ETIMEDOUT);
		return;
	}
	if (age_s < BACK_MIN_S || !lr_ble_smp_available() || lr_ble_smp_open(NULL) ||
	    img_state_read(&r) || !r.slot[0].present || !r.slot[0].hash_len) {
		return;
	}
	if (r.slot[0].hash_len == s.sha_len && memcmp(r.slot[0].hash, s.sha, s.sha_len) == 0) {
		if (r.slot[0].confirmed) {
			strncpy(s.new_fw, r.slot[0].ver, sizeof(s.new_fw) - 1);
			s.state = N_DONE;
			s.err = 0;
			(void)lr_ble_auth_enable(false, 0); /* sensor link: Just Works again at its next connect */
			LOG_INF("node update done: node runs %s (confirmed)", s.new_fw);
		}
		return; /* trial image booted, not confirmed yet: keep waiting */
	}
	if (age_s > 30 && !r.slot[1].pending) {
		/* old image running again and nothing pending: MCUboot reverted */
		fail(-ECANCELED);
	}
}

int node_ota_status(char *buf, size_t len)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (s.state == N_REBOOT) {
		check_back();
	}
	uint16_t ci = 0, lat = 0, to = 0;
	int perr = 0;

	(void)lr_ble_link_info(&ci, &lat, &to, &perr);
	int n = snprintf(buf, len,
			 "{\"state\":\"%s\",\"off\":%u,\"size\":%u,\"err\":%d,\"mtu\":%u,"
			 "\"node_fw\":\"%s\",\"new_fw\":\"%s\","
			 "\"ci\":%u,\"lat\":%u,\"to\":%u,\"perr\":%d}",
			 state_name[s.state], (unsigned int)s.off, (unsigned int)s.size, s.err,
			 (unsigned int)s.mtu, s.old_fw, s.new_fw, ci, lat, to, perr);

	k_mutex_unlock(&lock);
	return (n < 0 || (size_t)n >= len) ? -ENOMEM : n;
}

static int node_ota_init(void)
{
	k_work_init_delayable(&idle_work, idle_fn);
	return 0;
}

SYS_INIT(node_ota_init, APPLICATION, 0);
