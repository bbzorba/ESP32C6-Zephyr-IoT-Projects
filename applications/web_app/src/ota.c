/*
 * Firmware updates (see BOOTLOADER.md).
 *
 * New images arrive over Wi-Fi through Zephyr's mcumgr UDP transport
 * (port 1337), which needs no code here. MCUboot swaps an uploaded image in
 * for a trial boot; it is kept only if this firmware confirms it.
 *
 * We confirm once the hub is back online (Wi-Fi + IPv4 address): that proves
 * the new image can still receive the next update. If it never gets online,
 * the Wi-Fi recovery in wifi.c reboots after 5 minutes and MCUboot restores
 * the previous image.
 *
 * A confirmed firmware then installs a bootloader staged in slot 1, if
 * there is one (bl_update.c).
 *
 * mcumgr itself has no authentication, so every command is refused
 * (MGMT_ERR_EACCESSDENIED) unless the OTA window is open: for
 * CONFIG_APP_OTA_WINDOW_S after POST /api/ota/open (X-Hub-Token) or after
 * boot, extended by each accepted command. The boot window is the escape
 * hatch: a power cycle always allows an update, even with a broken API.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <app_version.h>

#include "app.h"

LOG_MODULE_REGISTER(ota, LOG_LEVEL_INF);

static void confirm_work_handler(struct k_work *work)
{
	int ret;

	ARG_UNUSED(work);

	if (!boot_is_img_confirmed()) {
		ret = boot_write_img_confirmed();
		if (ret) {
			LOG_ERR("Could not confirm firmware %s (%d)", APP_VERSION_STRING, ret);
			return;
		}
		LOG_INF("Firmware %s confirmed, it stays installed", APP_VERSION_STRING);
	}

	/* Only a confirmed firmware touches the bootloader */
	bl_update_check();
}

/* Flash writes don't belong in the network event callback */
static K_WORK_DEFINE(confirm_work, confirm_work_handler);

void ota_online(void)
{
	k_work_submit(&confirm_work);
}

/* Uptime (s) until which mcumgr commands are accepted; starts as the boot
 * window. Seconds fit an atomic_t, so the HTTP and mcumgr threads need no lock.
 */
static atomic_t window_until_s = ATOMIC_INIT(CONFIG_APP_OTA_WINDOW_S);
static atomic_t denied_log_s = ATOMIC_INIT(-60);

void ota_window_open(void)
{
	atomic_set(&window_until_s, (atomic_val_t)k_uptime_seconds() + CONFIG_APP_OTA_WINDOW_S);
	LOG_INF("OTA window open for %d s", CONFIG_APP_OTA_WINDOW_S);
}

bool ota_window_active(void)
{
	return (atomic_val_t)k_uptime_seconds() < atomic_get(&window_until_s);
}

void ota_window_extend(void)
{
	if (ota_window_active()) {
		atomic_set(&window_until_s,
			   (atomic_val_t)k_uptime_seconds() + CONFIG_APP_OTA_WINDOW_S);
	}
}

static enum mgmt_cb_return smp_gate(uint32_t event, enum mgmt_cb_return prev_status,
				    int32_t *rc, uint16_t *group, bool *abort_more, void *data,
				    size_t data_size)
{
	atomic_val_t now = (atomic_val_t)k_uptime_seconds();

	ARG_UNUSED(event);
	ARG_UNUSED(prev_status);
	ARG_UNUSED(group);
	ARG_UNUSED(data);
	ARG_UNUSED(data_size);

	if (now < atomic_get(&window_until_s)) {
		/* Keeps a long upload going */
		atomic_set(&window_until_s, now + CONFIG_APP_OTA_WINDOW_S);
		return MGMT_CB_OK;
	}
	if (now - atomic_get(&denied_log_s) >= 60) {
		atomic_set(&denied_log_s, now);
		LOG_WRN("mcumgr command refused: OTA window closed");
	}
	*rc = MGMT_ERR_EACCESSDENIED;
	*abort_more = true;
	return MGMT_CB_ERROR_RC;
}

static struct mgmt_callback smp_gate_cb = {
	.callback = smp_gate,
	.event_id = MGMT_EVT_OP_CMD_RECV,
};

/* Restart for an update: keep the unfinished 5-minute values and the clock */
static enum mgmt_cb_return before_reset(uint32_t event, enum mgmt_cb_return prev_status, int32_t *rc,
					uint16_t *group, bool *abort_more, void *data, size_t data_size)
{
	ARG_UNUSED(event);
	ARG_UNUSED(prev_status);
	ARG_UNUSED(rc);
	ARG_UNUSED(group);
	ARG_UNUSED(abort_more);
	ARG_UNUSED(data);
	ARG_UNUSED(data_size);

	history_flush();
	wallclock_keep();
	return MGMT_CB_OK;
}

static struct mgmt_callback reset_cb = {
	.callback = before_reset,
	.event_id = MGMT_EVT_OP_OS_MGMT_RESET,
};

static int smp_gate_init(void)
{
	mgmt_callback_register(&smp_gate_cb);
	mgmt_callback_register(&reset_cb);
	return 0;
}

/* Before the UDP transport can receive anything (it waits for an address) */
SYS_INIT(smp_gate_init, APPLICATION, 0);

static const char *reset_cause = "unknown";

/* Why the chip last reset: tells a power cut from a Wi-Fi watchdog reboot
 * ("software", wifi.c and OTA) or a crash ("panic").
 */
static void read_reset_cause(void)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} causes[] = {
		{ RESET_BROWNOUT, "brownout" },
		{ RESET_CPU_LOCKUP, "panic" },
		{ RESET_WATCHDOG, "watchdog" },
		{ RESET_POR, "power-on" },
		{ RESET_PIN, "reset pin" },
		{ RESET_SOFTWARE, "software" },
		{ RESET_LOW_POWER_WAKE, "deep sleep" },
	};
	uint32_t cause;

	if (hwinfo_get_reset_cause(&cause) != 0) {
		return;
	}
	for (size_t i = 0; i < ARRAY_SIZE(causes); i++) {
		if (cause & causes[i].bit) {
			reset_cause = causes[i].name;
			if (causes[i].bit == RESET_SOFTWARE) {
				const char *why = wifi_take_reboot_note();

				if (why != NULL) {
					reset_cause = why;
				}
			}
			return;
		}
	}
}

void ota_log_boot(void)
{
	read_reset_cause();
	LOG_INF("Firmware %s (%s), reset: %s", APP_VERSION_STRING,
		boot_is_img_confirmed() ? "confirmed" : "trial boot, confirms when online",
		reset_cause);
}

const char *ota_reset_cause(void)
{
	return reset_cause;
}

const char *ota_version(void)
{
	return APP_VERSION_STRING;
}

bool ota_confirmed(void)
{
	return boot_is_img_confirmed();
}
