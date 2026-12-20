/*
 * Sensor readings, taken together on each sampler tick and cached so HTTP
 * requests never wait on a sensor. Hub: ESP32-C6 die temperature.
 * Environment: BME688 (bme688.c) and SCD40 CO2 (scd40.c).
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/sys_heap.h>
#include "app.h"
#include "living_room_ble.h"

static const struct device *const die_temp = DEVICE_DT_GET(DT_ALIAS(die_temp0));

/*
 * Zephyr initialises each sensor driver once at boot and remembers a failure
 * for good (device_init() then returns -EALREADY). To pick up a sensor that
 * is plugged in later, or that dropped off the bus and came back, clear the
 * device's init state and run its init again.
 */
bool sensor_probe(const struct device *dev, bool force)
{
	if (device_is_ready(dev) && !force) {
		return true;
	}
	dev->state->initialized = false;
	dev->state->init_res = 0;
	(void)device_init(dev);
	return device_is_ready(dev);
}

static struct readings latest = { .env_state = -EAGAIN, .co2_state = -EAGAIN };
static K_MUTEX_DEFINE(lock);

/* Busy share of the CPU since the last call, from the kernel's thread
 * usage accounting (CONFIG_SCHED_THREAD_USAGE_ALL).
 */
/* RAM in use at run time: the system heap (k_malloc pool; Wi-Fi, HTTP, MQTT
 * buffers come from here) and the thread stack with the least headroom. The
 * linker's "RAM 99 %" is the static reservation (stacks, pools, heap arenas),
 * not what is in use. Stack scan once a minute (it walks every stack).
 */
extern struct k_heap _system_heap;

struct stack_min {
	size_t unused[3];      /* the three threads with the least unused stack, ascending */
	const char *name[3];
};

static void stack_cb(const struct k_thread *t, void *user)
{
	struct stack_min *m = user;
	size_t unused;

	if (k_thread_stack_space_get(t, &unused) != 0) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		if (unused < m->unused[i]) {
			for (int j = 2; j > i; j--) {
				m->unused[j] = m->unused[j - 1];
				m->name[j] = m->name[j - 1];
			}
			m->unused[i] = unused;
			m->name[i] = k_thread_name_get((k_tid_t)t);
			break;
		}
	}
}

static char stack_low[72]; /* "name:bytes,name:bytes,name:bytes" */

static void ram_usage(struct readings *r, bool scan_stacks)
{
	static struct stack_min last = { { SIZE_MAX, SIZE_MAX, SIZE_MAX } };
	struct sys_memory_stats hs;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &hs) == 0) {
		size_t total = hs.allocated_bytes + hs.free_bytes;

		r->heap_pct = total ? 100.0 * hs.allocated_bytes / total : 0;
		r->heap_peak_pct = total ? 100.0 * hs.max_allocated_bytes / total : 0;
	}
	if (scan_stacks) {
		struct stack_min m = { { SIZE_MAX, SIZE_MAX, SIZE_MAX } };
		int n = 0;

		k_thread_foreach_unlocked(stack_cb, &m);
		last = m;
		stack_low[0] = '\0';
		for (int i = 0; i < 3 && m.unused[i] != SIZE_MAX && n < (int)sizeof(stack_low); i++) {
			n += snprintf(stack_low + n, sizeof(stack_low) - n, "%s%s:%u", i ? "," : "",
				      m.name[i] ? m.name[i] : "?", (unsigned int)m.unused[i]);
		}
	}
	r->stack_min_free = last.unused[0] == SIZE_MAX ? 0 : last.unused[0];
	r->stack_min_thread = last.name[0] ? last.name[0] : "";
	r->stack_low = stack_low;
}

static double cpu_load_pct(void)
{
	static uint64_t last_all, last_busy;
	k_thread_runtime_stats_t s;
	double pct = 0.0;

	if (k_thread_runtime_stats_all_get(&s) == 0) {
		uint64_t all = s.execution_cycles - last_all;
		uint64_t busy = s.total_cycles - last_busy;

		if (all > 0) {
			pct = 100.0 * (double)busy / (double)all;
		}
		last_all = s.execution_cycles;
		last_busy = s.total_cycles;
	}
	return pct;
}

void sensors_sample(void)
{
	struct readings r = { .at = k_uptime_seconds() };
	struct sensor_value val;

	static uint32_t tick;
	/* once a minute: node link RSSI and the stack scan (published every minute) */
	bool minute = (tick++ % (60 / SAMPLE_PERIOD_S)) == 0;

	r.cpu_load_pct = cpu_load_pct();
	ram_usage(&r, minute);

	r.chip_ok = device_is_ready(die_temp) && sensor_sample_fetch(die_temp) == 0 &&
		    sensor_channel_get(die_temp, SENSOR_CHAN_DIE_TEMP, &val) == 0;
	if (r.chip_ok) {
		r.chip_temp_c = sensor_value_to_double(&val);
	}

	r.env_state = bme688_read(&r);
	r.co2_state = scd40_read(&r);
	calib_tick(&r);
	{
		struct lr_status lr;

		if (minute) {
			lr_ble_poll_rssi();
		}
		lr_ble_get(&lr);
		r.lr_age_s = lr.have_data ? (uint32_t)((k_uptime_get() - lr.last_rx_ms) / 1000) : 0;
		r.lr_online = lr.connected && lr.have_data && r.lr_age_s < CONFIG_APP_NODE_OFFLINE_S;
		r.lr_heartbeat = lr.heartbeat;
		/* 0xFFFFFFFF milli-lux = node has no / failed light sensor -> N/A (-1) */
		r.lux = lr.milli_lux == 0xFFFFFFFFu ? -1.0 : lr.milli_lux / 1000.0;
		r.lr_moist_n = MIN(lr.moist_n, sizeof(r.lr_moist));
		memcpy(r.lr_moist, lr.moist, r.lr_moist_n);
		r.lr_gas_mv = (r.lr_online && lr.gas_valid) ? lr.gas_mv : -1;
		r.lr_gas_alarm = r.lr_online && lr.gas_valid && lr.gas_alarm;
		r.lr_gas_warmup = r.lr_online && lr.gas_valid && lr.gas_warmup;
		r.lr_rssi = (lr.rssi != LR_RSSI_NONE && lr.rssi_ms != 0 &&
			     k_uptime_get() - lr.rssi_ms < 120000) ? lr.rssi : 0;
	}
	nodes_rover_state(&r.m7_state, &r.health_state);

	k_mutex_lock(&lock, K_FOREVER);
	latest = r;
	k_mutex_unlock(&lock);
}

void sensors_get(struct readings *out)
{
	k_mutex_lock(&lock, K_FOREVER);
	*out = latest;
	k_mutex_unlock(&lock);
}
