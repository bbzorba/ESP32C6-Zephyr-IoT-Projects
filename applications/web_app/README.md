# Home Hub (web_app) – developer manual

ESP32-C6 + Zephyr. Joins the home Wi-Fi, serves a dashboard on port 80,
reads a BME688 and an SCD40 CO₂ sensor, keeps a named list of every device on the LAN, collects
reports from client nodes and publishes everything over MQTT.

| Document | Content |
|---|---|
| this README | set up, build, flash, update, test, interfaces |
| [ARCHITECTURE.md](ARCHITECTURE.md) | firmware architecture: memory, threads, modules, timing |
| [BOOTLOADER.md](BOOTLOADER.md) | boot chain, application and bootloader updates, rollback |

## 1. Setup (WSL / Linux, once per machine)

From the workspace root:

1. [Zephyr SDK](https://github.com/zephyrproject-rtos/sdk-ng/releases) 0.17.3
   with the `riscv64-zephyr-elf` toolchain.
2. `make setup HOST_PYTHON=python3.10` – creates `.venv-wsl` (Zephyr needs
   Python ≥ 3.10), fetches Zephyr, esptool, imgtool, smpmgr and the
   Espressif Wi-Fi blobs. The Makefile uses the venv's tools without
   activating it.
3. `cp applications/web_app/wifi.conf.example applications/web_app/wifi.conf`
   and fill in SSID and password (git-ignored).
4. Signing key, once, then **back it up** (git-ignored; without it only USB
   updates work):
   `.venv-wsl/bin/imgtool keygen -k applications/web_app/keys/hub-signing-key.pem -t ecdsa-p256`
5. Board USB into WSL (admin PowerShell; `bind` only once):
   `usbipd bind --busid <id>`, then `wsl -u root -- modprobe vhci_hcd` and
   `usbipd attach --wsl --busid <id>` → `/dev/ttyUSB0`.

## 2. Build, flash, update

```bash
make build                          # MCUboot + signed app (sysbuild)
make flash PORT=/dev/ttyUSB0        # USB: MCUboot at 0x0 + app at 0x20000
make ota                            # Wi-Fi: application
make ota-bootloader                 # Wi-Fi: MCUboot itself
make recover PORT=/dev/ttyUSB0      # USB: application only, MCUboot untouched
```

`HUB_IP=…` overrides the hub address (default `192.168.178.172`).

- **Application:** bump `VERSION`, `make build`, `make ota`. Waits until
  the hub answers (up to 6 min), uploads, resets and returns once the hub
  runs the new image and has confirmed it.
- **Bootloader:** change MCUboot (`sysbuild/mcuboot.conf`, or a new
  Zephyr/MCUboot), `make build`, then **`make ota-bootloader` first** and
  `make ota` afterwards if the app changed too (an app upload overwrites
  the staged bootloader). It returns once the hub has installed and
  verified the new MCUboot and booted through it. Don't cut power during
  the ≤ 0.5 s write, see BOOTLOADER.md §3.
- `/api/status` shows `fw` (version), `fw_confirmed` and `bl` (result of
  the last bootloader update since boot: `none`, `installed <sha>`,
  `rejected`, `failed, retrying`).

## 3. Standalone operation

Once flashed, the hub needs only 5 V (any USB power supply) and Wi-Fi:
every later update of the application and the bootloader goes over Wi-Fi.
Keep a USB cable for the rare cases the hub can't recover by itself: a
power cut during a bootloader write, or a firmware that never reaches the
network twice in a row.

After power-up the hub is online in ~10 s, or under 2 min when the Wi-Fi
driver hangs after the power-on (the hub detects that and reboots itself);
`make ota` waits for that.

## 4. Testing

| Test | How | Expected |
|---|---|---|
| USB install | `make build && make flash PORT=/dev/ttyUSB0` | serial log `Online: http://<ip>/` |
| OTA | bump `PATCHLEVEL`, `make build && make ota` | `ota: done…`; dashboard shows the new version |
| Rollback | `make ota`, then press RESET within ~5 s of the hub restarting (before it is online) | serial `Swap type: revert`; previous version, confirmed |
| Unreachable hub | `make ota HUB_IP=192.168.178.250 OTA_WAIT_S=15` | one-line error after 15 s |
| Bootloader OTA | `make ota-bootloader` | `ota: done, the hub boots through the new bootloader`; `bl` = `installed …` |
| Bootloader verify | `.venv-wsl/bin/esptool --port /dev/ttyUSB0 read-flash 0x0 <size> bl.bin`, `cmp` with `build/mcuboot/zephyr/zephyr.bin` | identical |
| Bad bootloader | stage an image signed with another key | `bl` = `rejected`, 0x0 untouched |
| App-only USB | `make recover PORT=/dev/ttyUSB0` | app boots through the existing MCUboot |
| Power-on | unplug and replug the hub (or open `/dev/ttyUSB0`, which resets it) | online within 2 min, also when the Wi-Fi driver hangs (`Driver stuck connecting, rebooting`) |

Serial log: `make monitor PORT=/dev/ttyUSB0` (Ctrl+] quits). Opening the port
resets the board.

## 5. Sensor wiring (I2C0)

| BME688 breakout | ESP32-C6-DevKitC |
|---|---|
| VCC / VIN | 3V3 |
| GND | GND |
| SDA / SDI | GPIO6 |
| SCL / SCK | GPIO7 |
| SDO | GND → 0x76, 3V3 → 0x77 (both are in the overlay) |
| CS | 3V3 (selects I2C) |

| SCD40 breakout | ESP32-C6-DevKitC |
|---|---|
| VDD | 3V3 |
| GND | GND |
| SDA | GPIO6 |
| SCL | GPIO7 |

The SCD40 shares the bus at 0x62 and measures every 30 s (low-power periodic
mode, less self-heating); the first CO₂ value comes about 30 s after power-up. Accuracy ±(50 ppm + 5 %).

- **Pressure compensation:** each reading uses the BME688's pressure, or
  `CONFIG_APP_SCD40_PRESSURE_HPA` (963 hPa, Munich) without a BME688.
  `/api/status` shows the value in use as `env.co2_pressure_hpa`.
- **Calibration:** automatic self-calibration is on (factory default); it
  needs fresh air (about 420 ppm) at least once a week. To check: put the
  sensor at an open window or outside for 5 minutes; it should read about
  400–480 ppm. If not, recalibrate there after 3+ minutes in that air:
  `curl -X POST -d 420 http://<hub ip>/api/co2/calibrate`. The result shows
  in `/api/status` as `env.co2_cal`. The bus needs pull-ups: the
BME688 board has them; with the SCD40 alone, its board must have them too.

3.3 V only. A missing sensor is looked for again every 30 s, so sensors can
be connected (or re-seated) while the hub runs; no reset needed.
A BME688 that stops answering or returns nonsense gets an I2C bus clear and
a soft reset before it is initialised again (also after a hub reboot, which
doesn't cut the sensor's power). `/api/status` `env.err`, `env.err_at`,
`env.fails` and `env.recoveries` show the last error since boot: -5 no
answer on I2C, -11 answers but no new data, -34 nonsense values, -19 never
found. If CS loses its 3V3 even briefly, the chip switches to SPI until its
power is removed: only re-seating CS and power-cycling the hub helps then.
The BME688/BME680 gas heater is switched off after each sensor init (the
driver would heat the plate to 320 °C on every reading, which makes
temperature read high and humidity low). A BME680 (e.g. CJMCU-680) works
with the same code. `CONFIG_APP_BME_TEMP_OFFSET_CENTI` corrects remaining
board heat (e.g. `-150` for 1.5 °C); humidity is recomputed for it.
Gas resistance (VOC, since 1.6.0): Zephyr's `bosch,bme680` driver uses the
BME680's gas registers and formula, which are wrong for the BME688, so
`bme688.c` measures it itself (`bme688_gas.h`): once per 5 minutes, right
after a normal reading, 150 ms at 320 °C, heater off otherwise. Temperature
and humidity change by 0.01 °C / 0.1 %RH at most. `env.gas_kohm` in the MQTT
state (left out without a value) and `/api/status` (0 = none), history series
`gas_kohm`. Lower = more vapours; no absolute scale, not a safety alarm.
`env.gas_err`: 1 I2C, 2 not a BME688, 3 sensor restarted, 4 timeout, 5 heater
not at its temperature. A failed gas measurement never affects the other values.

Power (calculated, not measured): 12 mA (datasheet) x 3.3 V x 150 ms = 6 mJ per
measurement, 0.00017 kWh per year; the hub itself needs roughly 3-4 kWh.

## 6. Interfaces

**Status LED** (onboard WS2812): off to save power. With `CONFIG_APP_STATUS_LED=y`:
blue = connecting, green = online, purple = LAN scan running. The red power LED
is wired to 3V3 and can't be switched by firmware.

**HTTP (port 80)**

| Method | Path | Returns |
|---|---|---|
| GET | `/` | dashboard |
| GET | `/api/calibration` | stored sensor offsets, auto-calibration state, raw BME688 and SCD40 T/RH (read-only) |
| POST | `/api/calibrate` | JSON `{"action":"set","bme_t":-6,"bme_rh":13,"bme_p":0,"scd_t":4,"asc":true}` (any subset; limits BME688 dT +-10 C, dRH +-20, dP +-20 hPa, SCD40 dT 0..20 C), `{"action":"auto"[,"ref_t","ref_rh","ref_p"]}` (5 min average vs SCD40 or given references, clamped to 5 C / 15 %RH) or `{"action":"reset"}` (BME688 offsets to 0) |
| POST | `/api/co2/calibrate` | SCD40 forced recalibration, body: reference ppm (default 420) |
| POST | `/api/ota/open` | Opens the mcumgr (OTA) window for 5 min, answers `{"open":true,"seconds":300}` |
| GET | `/api/status` | firmware, BME688, SCD40 CO₂, chip temperature, CPU load, Wi-Fi, scan state |
| GET | `/api/devices` | LAN devices: name, IP, MAC, online, first/last seen |
| POST | `/api/scan` | starts a scan now (`{"started":false}` if one is running) |
| POST | `/api/node` | report from a client node |
| GET | `/api/nodes` | latest report of every node |

`living_room.rssi` (1.3.15+) is the dBm the hub receives the node with: HCI Read RSSI of the live link once a minute, else the RSSI of its last advertisement; 0 = unknown (nothing in the last 2 min). Same field in the MQTT state.
`heap_pct` / `heap_peak_pct` (1.3.15+) are the system heap (k_malloc pool) in use now / at its peak since boot, `stack_min_free` / `stack_min_thread` the thread with the least unused stack (checked once a minute). The MQTT `hub` block carries `ram_pct` (= `heap_pct`) every minute. The linker's ~99 % RAM figure is the static reservation (stacks, buffer pools, heap arenas), not what is in use.
`living_room.lux` is -1 (N/A) when the node has no / a failed light sensor (nRF sends 0xFFFFFFFF milli-lux; 1.3.14+), and 0 while the node is offline; the same in the MQTT state. N/A samples are left out of the 5-min lux history averages.


`wifi.drops` counts lost Wi-Fi links since boot; `drop_at` (uptime) and `drop_reason` (802.11 / `wifi_err_reason_t` code) belong to the last one, `fails` / `fail_reason` to the attempts to join again, `restarts` to the driver restarts in that outage. After a `wifi-offline` / `wifi-stuck` reboot `prev_reason`, `prev_fails`, `prev_fail_reason` and `prev_link` (Wi-Fi/DHCP state) describe the outage before it. `mqtt_why_rc` is the errno of the last dropped MQTT session. `mqtt_connects` / `mqtt_fails` count the connection attempts, `mqtt_fail_stage` is where the last one failed (1 DNS, 2 TCP/TLS, 3 CONNACK) with `mqtt_fail_rc`, `mqtt_connack_ms` / `mqtt_connack_max_ms` how long the broker took to answer, `mqtt_addrs` how many addresses its name has.

**Client node report** (POST `/api/node` every 10 s, raw UTF-8):

```json
{"id":"imx8mpevk","model":"NXP FRDM-IMX8MPLUS",
 "sensors":[{"name":"CPU temperature","value":46.0,"unit":"°C"}]}
```

Up to 4 nodes × 16 sensors (name ≤ 23 bytes, unit ≤ 7). A new node needs
no change on the hub or the website. Example client:
[NXP-imx8MPlus-applications](https://github.com/bbzorba/NXP-imx8MPlus-applications) (`home_hub_node`).

**MQTT** (`broker.hivemq.com:1883`, both retained; Kconfig `CONFIG_APP_MQTT_*`)

| Topic | Content |
|---|---|
| `bbzorba/home-hub/v1/state` | hub, BME688, SCD40 CO₂ (`env.co2_ok`, `env.co2_ppm`), all nodes (JSON), every 60 s (`CONFIG_APP_MQTT_STATE_INTERVAL_S`) |
| `bbzorba/home-hub/v1/history/<key>` | last 24 h as 5-minute values, **one retained message per series** (1.3.18+; before: one `history` message, now deleted): `{"step":300,"end":<unix s>,"<key>":[...]}` for `temp_c` `humidity` `pressure_hpa` `co2_ppm` `lux` `soil1`..`soil6` (sent once the sensor had a reading in the 24 h), and `m7` / `health` strings with one character per 5 min (`1` OK, `0` not OK at least once, `-` no data; Drone/Rover node). Published after each 5 min. Kept in LP RAM and, slot by slot, in flash (`hist_flash.c`), so readings taken while offline survive a reboot and are sent after the next connect; after a restart flash and the retained parts are merged before anything is published. After a power cut without network there is no clock, those readings have no time and are lost; each part ≤ 1.8 KB, so the MQTT buffer is 6 KB |
| `bbzorba/home-hub/v1/status` | `online` (again every minute); last will `offline` |

`hub.reset` is why the chip last restarted (`power-on`, `brownout`,
`software` = OTA or a crash, `wifi-offline` / `wifi-stuck` / `mqtt-stuck` / `net-stuck` = recovery reboot, `panic`, `watchdog`, `reset pin`); the
same value is in `/api/status` as `reset`.

`state` starts with `"ts"`: when the readings were taken, in Unix seconds
(UTC), from a clock synced over SNTP (`CONFIG_APP_SNTP_SERVER`, default
`pool.ntp.org`) after Wi-Fi comes up and every 6 h. Until the first sync
`ts` is left out and the live page uses the arrival time.

```json
{"ts":1764424800,"hub":{...},"env":{...},"nodes":{...}}
```

**mcumgr**: UDP 1337, groups OS and image. Commands are refused unless the
OTA window is open: `POST /api/ota/open` (token) or the first 5 min after boot;
each accepted command extends it by 5 min (`src/ota.c`).

## 7. Source files

| File | Job |
|---|---|
| `src/main.c` | start-up, 10 s sampler tick, status LED |
| `src/wifi.c` | Wi-Fi station, reconnect, offline watchdog |
| `src/calib.c` | calibration offsets (settings/NVS in the `storage` partition), BME688 auto routine |
| `src/sensors.c`, `src/bme688.c`, `src/scd40.c` | chip temperature, CPU load, BME688, SCD40 CO₂ |
| `src/lan_scan.c` | ARP sweep + reverse DNS |
| `src/nodes.c` | client node reports |
| `src/web_api.c` | HTTP server, JSON API |
| `src/mqtt_pub.c` | MQTT publisher |
| `src/wallclock.c` | Unix time over SNTP for the MQTT `ts` field |
| `src/history.c` | 24 h of 5-minute averages for the MQTT `history` topic |
| `src/hist_flash.c` | ring of finished 5-minute slots in flash; host test: `gcc -Wall -Wextra -Isrc tests/hist_flash_test.c src/hist_flash.c -o /tmp/hf_test && /tmp/hf_test` |
| `src/ota.c` | confirms the running image |
| `src/bl_update.c` | installs a staged bootloader |
| `src/static_web_resources/index.html` | dashboard (gzipped into flash) |
| `sysbuild.conf`, `sysbuild/mcuboot.conf` | MCUboot build settings |
