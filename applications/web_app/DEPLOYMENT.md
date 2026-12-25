# Deployment: build, flash, debug

All commands run in WSL from the repo root. Workspace (since 2026-12-15, WSL ext4, user `bbzorba`):
`/home/bbzorba/work/ESP32/ESP32C6-Zephyr-IoT-Projects` (moved from `F:\dev\ESP32\...`; Windows view:
`\\wsl.localhost\Ubuntu\home\bbzorba\work\...`). Nested west repos use `core.autocrlf=input` (CRLF files
from the old Windows checkout). The Zephyr SDK is in `/root/zephyr-sdk-0.17.3`, so builds run as root with
`BUILD_DIR=/root/build/web_app` (or move the SDK to build as `bbzorba`). Secrets (Wi-Fi password, API
token, MQTT credentials) live in git-ignored `wifi.conf`; the signing key in
`/root/.secrets/esp32-hub/hub-signing-key.pem` (ext4, mode 600; the Makefile
uses it by default, override with `SIGN_KEY=` or git-ignored `local.mk`). System overview: [SYSTEM_ARCHITECTURE.md](SYSTEM_ARCHITECTURE.md).

## Home Hub (ESP32-C6) — `ESP32C6-Zephyr-IoT-Projects`

| Step | Command |
|---|---|
| One-time setup | `make setup` (venv, west, Zephyr, blobs, imgtool) |
| Build (sysbuild + MCUboot) | `make build` (default `COMPILE_DIR=applications/web_app`) |
| Update over Wi-Fi (normal) | `make ota [HUB_IP=192.168.178.172]` → trial boot, auto-confirm when online, else rollback |
| Update bootloader over Wi-Fi | `make ota-bootloader` |
| First flash / USB | `make flash [PORT=...]` |
| Recover app over USB | `make recover [PORT=...]` |
| Serial log | `make monitor` |
| Debug (VS Code, OpenOCD) | `make debug`, then F5 |

Bump `applications/web_app/VERSION` before an OTA. MQTT uses TLS on 8883
(`CONFIG_APP_MQTT_TLS`, CA in `certs/`); changing the broker means changing the
CA. RAM is ~99.9 % used (TLS buffers): trim before adding big buffers.
`/api/status` shows `mqtt_err` (last connect result) and `mqtt_ok_at`.

OTA needs the API token (since 1.3.10): mcumgr (UDP 1337) refuses every
command (access denied) unless the OTA window is open. `make ota` opens it
itself with `POST /api/ota/open` + `X-Hub-Token`, token read from `wifi.conf`
(`HUB_CONF=` to override). The window lasts 5 min (`CONFIG_APP_OTA_WINDOW_S`)
and every accepted mcumgr command extends it. Manual smpmgr use: first
`curl -X POST -H "X-Hub-Token: …" http://<hub>/api/ota/open`.
Escape hatch: the window is also open for 5 min after every boot, so if the
API or token is broken, power-cycle the hub and run `make ota` within 5 min.
Rollback images are kept in
`/mnt/f/dev/.claude-notes/rollback-web_app-*.signed.bin`.

Sensor calibration (since 1.3.13, API token needed): offsets are stored in the
`storage` flash partition (Zephyr settings/NVS) and survive OTA. `GET /api/calibration`
shows them; `POST /api/calibrate` sets them (README, API table). SCD40 forced
recalibration (fresh outdoor air, 3+ min in it): `curl -X POST -H "X-Hub-Token: ..." -d 420 http://<hub>/api/co2/calibrate`.
The BME688 gas value (since 1.6.0) is only compared with its own last 24 h, so there is no gas baseline to reset.
Since 1.3.14 the BME688 also has a two-point (linear) mode: `{"action":"set","bme_t_gain":g,"bme_t":b,
"bme_rh_gain":g,"bme_rh":b}` gives T = g*raw + b and RH = g*raw + b (no humidity recompute); a gain of 0
switches back to offset-only. Fitted 2026-12-11 from indoor (raw 25.60 C / 40.28 % = 21.0 C / 53 %, user
reference) and outdoor (raw 4.64 C / 61.1 % = 3.3 C / 79 %, Open-Meteo Munich-Aubing 13:00): T gain 0.8443,
offset -0.62 C; RH gain 1.2482, offset +2.72 %. SCD40 FRC done outdoors 2026-12-11 (425 ppm, -3 ppm).

## Living-room node (nRF54L15 DK) — `nRF54L15-Zephyr-BLE-Projects`

The J-Link is attached to Windows, so the `-win` targets call the Windows tools.

| Step | Command |
|---|---|
| Setup | `make setup` |
| Build | `make build APP=basak-plant-world-BLE` |
| Flash | `make flash-win APP=basak-plant-world-BLE` |
| Serial log (COM24) | `make monitor-win` |
| BLE test from PC | `make ble-test` |
| Debug | `make debug APP=basak-plant-world-BLE` |
| OTA over BLE (PC) | bump `applications/basak-plant-world-BLE/VERSION`, `make build APP=basak-plant-world-BLE`, `make ota-win APP=basak-plant-world-BLE` |
| OTA check / pairing | `make ota-win APP=basak-plant-world-BLE OTA_ARGS=--check` (`--repair`, `--unpaired-test`) |
| **OTA through the hub** (since hub 1.3.19) | `make build APP=basak-plant-world-BLE`, then `make ota-node APP=basak-plant-world-BLE [HUB_IP=...]` (nRF repo; no Bluetooth on the PC needed) |

Firmware updates (details: nRF repo README, "Firmware updates over BLE"):
MCUboot (sysbuild, swap using move, ED25519) + mcumgr SMP over BLE (image + os
groups). `make flash-win` now erases 0x0-0x174000 (bonds kept) and writes MCUboot + the signed app.
Signing key `/root/.secrets/nrf-node/node-signing-key.pem` (600; its own key,
not the hub's), backup in the nRF repo's git-ignored `applications/basak-plant-world-BLE/keys/`;
override with `SIGN_KEY=` in the git-ignored `local.mk`.
The SMP characteristic needs an authenticated link: pair with LESC passkey
entry, passkey in the git-ignored `applications/basak-plant-world-BLE/passkey.conf`
(template `passkey.conf.example`). The hub's sensor characteristics are
unchanged (encrypted, Just Works), and the node accepts 2 connections, so the
hub stays connected during an update. A new image confirms itself once BLE is up;
otherwise (120 s trial timer, 30 s watchdog) it resets and MCUboot rolls back.
Phone: *nRF Connect Device Manager* -> `living-room-node` -> Image -> Firmware
Upgrade with `build/basak-plant-world-BLE/zephyr/zephyr.signed.bin`, mode "Test and
confirm", enter the passkey when asked.
Node update through the hub (`make ota-node`, `tools/hub_ota.py` in the nRF repo; hub `src/node_ota.c`):
PC -> HTTP `POST /api/ota/open`, then `/api/node-ota/{begin,chunk,finish}` + `GET status` (all `X-Hub-Token`,
refused unless the OTA window is open, same 5 min window as mcumgr) -> hub -> mcumgr SMP over the hub's existing BLE
link -> node. The signed image is streamed in 496-byte chunks, each forwarded to the node and acknowledged by it
before the HTTP reply (nothing stored on the hub, no big RAM buffer, offsets/lengths bounds-checked, strictly
sequential, resumable from the node's offset). `finish` checks that slot 1 holds the announced hash, marks it for
a trial boot and resets the node; the node confirms itself once BLE is up (MCUboot reverts otherwise) and
`status` reports `done` when the hub read back "slot 0 = new image, confirmed" (`failed`, err -140 = reverted).
The hub needs the node's passkey: `CONFIG_APP_NODE_PASSKEY` in the git-ignored `wifi.conf` (same value as the
node's `passkey.conf`). At `begin` the hub re-pairs with the node by passkey entry (LESC level 4: the SMP
characteristic needs an authenticated link); the sensor link is Just Works until then. Afterwards the node
holds an *authenticated* bond for the hub, which a Just Works pairing cannot replace, so after a hub reboot the
hub tries Just Works once, is refused and switches to the passkey by itself (node back online in ~15 s;
verified). **Do not make the passkey pairing the boot-time default**: that variant (hub 1.3.19 first build)
never came online and MCUboot rolled it back (cause not found; no hub serial available).
Speed (hub 1.4.3): the hub's ATT MTU is 247 (`CONFIG_BT_L2CAP_TX_MTU=247`, `BT_BUF_ACL_RX/TX_SIZE=251`; was 65, +3.3 KB
RAM, sram0 95.9 %); the relay writes MTU-3 bytes per connection event and uses the MTU actually negotiated (a peer with
a small MTU gets small writes, nothing to configure). 184 KB image: upload 294 s -> 176 s, whole `make ota-node`
324 s -> 199 s (twice, repeatable). Hub 1.4.2 fixed "hub cannot connect to node 1.4.0": the four characteristic
subscriptions were started at once and exhausted the ATT request buffers; they now run one after the other.
`GET /api/node-ota/status` also shows the BLE link parameters (`ci` x1.25 ms, `lat`, `to` x10 ms, `perr`).
Link tuning results (30-minute windows, hub RSSI of the node; details in the node's README): node TX +8 dBm
-90 -> -82.5 dBm (kept); hub TX +9 dBm no gain (reverted, `CONFIG_APP_BLE_TX_PWR_DBM`, default 3 = controller default).
The hub sets the sensor link's connection parameters itself (`LR_PARAM_LOW` 500 ms / latency 3 / 8 s timeout, and
`LR_PARAM_FAST` 60-100 ms / 10 s during a node update; 30 ms / 4 s dropped the weak link once and was not faster).
Rollback files: `.claude-notes/rollback-web_app-1.3.18.signed.bin` (hub), `rollback-basak-plant-world-1.3.2.signed.bin` (node).

Full RRAM backup before any USB flash: J-Link `savebin <file> 0x0 0x17D000`
(backups in `.claude-notes/backup-nrf54l15-*`).

### Living-room node, Wi-Fi variant (planned, not deployed)

`applications/basak-plant-world-WiFi` (nRF repo, 1.5.0): same sensors, no BLE; the node (nRF54L15 DK + ESP-01S, an
ESP8266 running Espressif AT firmware 1.7.x over UART 115200: TX P2.08, RX P2.10, RST P2.06; sensors on the v2.3 wiring
I2C22 P1.12/P1.11) joins the Wi-Fi and publishes straight to the MQTT broker over
TLS 1.2 (TLS terminates on the nRF54L15, the ESP8266 only carries TCP) (`bbzorba/home-hub/v1/living_room/status` retained online + Last Will offline, `.../living_room/state` retained
JSON every 60 s), so the hub's BLE central is no longer needed for it. Builds, **untested on hardware** (ESP-01S not
connected yet; it needs AT firmware >= 1.7, see the app README). Setup: copy `wifi.conf.example` to the git-ignored `wifi.conf`, `make build APP=basak-plant-world-WiFi`,
update over USB with `make flash` (no OTA over Wi-Fi). Details: that app's README.

DK supply: VDD must be 3.3 V for the TSL2591 (board default 1.8 V). Set without
a GUI with `nrfutil device x-execute-batch` (board-controller SMP group 64),
writing the full default pin map plus `[1,3300]`; see `.claude-notes/NOTES.md`.
Never write `[255,false]` alone: it disconnects the on-board debugger.
Wire the TSL2591 VIN to a plain VDD header pin (VDD:IO gives it no power; 3Vo is
an output). The boot log scans I2C22 and should show `answers at 0x29`.
Soil moisture (6x HW390, basak-plant-world-BLE 1.3.0, per-header dry/wet calibration from the nRF repo's moisture_calibration app): all VCC on DK VDD (always on), GND on GND.
S1 AOUT P1.13 (AIN6), S6 AOUT P1.06 (AIN2; uart20 RTS/CTS removed, VCOM flow control off),
S2-S5 AOUT on ADS1115 AIN0-3 (I2C22, ADDR to GND = 0x48, shared with the TSL2591).
Do not use P1.07 (CTS) or P1.14 (LED3). Each AOUT has a 1 MOhm pull-down on the shield:
no sensor / no ADS1115 = N/A (byte 255, -1 in /api/status and MQTT). The hub accepts up
to 8 values. Calibrate `MOIST_DRY_MV`/`MOIST_WET_MV` in `src/moisture.h`.
Hub 1.3.12+: the retained `history` topic has `soil1`..`soil6` (5-min averages, only sensors
with a reading in the last 24 h), so the live page's moisture chart has 24 h without the
browser being open. The message is ~8.5 KB with one sensor (buffer 10240 B, ~0.9 KB per
sensor): with more than ~2 extra sensors the last soil series are left out (log warning)
until the MQTT/TLS buffers grow.

## i.MX 8M Plus node — FRDM-iMX8MPlus-Yocto `apps/home_hub_node`

Python service `home-hub-node`, part of the Yocto image (`meta-bbz/recipes-bbz/home-hub-node`,
enabled at boot; RDEPENDS python3-paho-mqtt + ca-certificates). Since 2026-12-14 it publishes
**directly to MQTT** (broker.hivemq.com:8883, TLS, system CA store): `bbzorba/home-hub/v1/rover/state`
(60 s), `rover/history` (5 min), `rover/status` (online / last will offline), all retained. It still
POSTs `/api/node` to the hub while `HUB_TOKEN` is set (`/etc/default/home-hub-node`, 0600; baked in
from `BBZ_HUB_TOKEN` in the git-ignored `build-wayland/conf/site.conf`). Spec:
FRDM-iMX8MPlus-Yocto `docs/IMX_NODE_PROTOCOL.md` section 5. Build/deploy: FRDM-iMX8MPlus-Yocto
`docs/unified_UAV_architecture_docs/SOFTWARE_DEPLOYMENT.md` section 6b.
Check: subscribe to `bbzorba/home-hub/v1/rover/#`; the live page's Drone/Rover tab and the Hub
topology's i.MX -> broker "MQTT" link turn live.

## Bathroom node (FPB-RX140 + ESP-01S + BME680) — `Renesas-RX140-Zephyr-LP-Applications` `applications/bathroom_node`

Standalone node (the bathroom node until 2026-12-24), powered over USB. Once a minute it wakes up, measures, publishes
**directly to the MQTT broker** over TLS (not via the hub) and sleeps: retained `bbzorba/home-hub/v1/bathroom/state` and
`.../bathroom/status` (online / last will offline), `.../bathroom/history` (24 h, 5 min averages, also kept in its flash:
a power cut loses at most the running 5 min).
Update over the air (from that repo; details in its `applications/bathroom_node/OTA.md`):
`applications/bathroom_node/tools/build.sh`, then `applications/bathroom_node/tools/ota.py` (bootloader: `--bootloader`). It waits
until the node is awake, so it takes 1-2 minutes.
Check: subscribe to `bbzorba/home-hub/v1/bathroom/#`; the live page's Bathroom tab and the Hub
topology's bathroom -> broker "MQTT" link turn live. The hub needs no change.
Log without a USB-UART adapter: `tools/bathroom_log.sh` in that repo (topic `.../bathroom/log`).
Jumper J4: open only for a rescue flash over the board's USB, closed for normal use (else no start after a power cut).

## Study room node (BeagleBone Black) — folder `BeagleBone_Black/BeagleBoneBlack-Yocto`

Own Yocto Linux, address `bbb.fritz.box`. As user `bbzorba`, from that folder: raise `DISTRO_VERSION` in
`meta-bbb-hardened/conf/distro/bbb-hardened.conf`, `make build`, `make emu` (all ways back, in the emulator), `make flash`
(signed update over Ethernet, about 90 s until it is back; a system that does not start or has no network goes back by itself).
`make status`, `make ssh`. Keys in `keys/` (git-ignored), copy in `/root/.secrets/bbb-node/`. First installation without a card
reader: README there. The old Debian on the internal memory is complete except for its first-stage loader
(`F:\dev\workspace_backups\bbb-debian-emmc-20261225.img.zst`, sector 256 also as its own file).

## Website — `bbzorba.github.io`

`python build.py` builds locally. Push to `main` deploys via GitHub Actions
(`pages.yml`). Check https://bbzorba.github.io/live afterwards.

## Verify after a deployment

1. `GET /api/status` with `X-Hub-Token`: `fw` is the new version, `fw_confirmed` is true.
2. `/api/status` values change every 10 s (sampler tick); `living_room.online` is
   true (it turns false only after 90 s without node data, `CONFIG_APP_NODE_OFFLINE_S`).
3. The MQTT `bbzorba/home-hub/v1/state` topic arrives every ~60 s
   (`CONFIG_APP_MQTT_STATE_INTERVAL_S`; `mqtt_ok_at` in `/api/status` advances
   by ~60), `mqtt_err` is 0. The live page shows the hub offline only after 90 s
   without a message.
4. The live page shows fresh data with no console errors.

## Hub 1.4.0 (MQ-2 gas data from the plant node)

New optional GATT characteristic `a7c10005-1b2c-4d3e-8f90-6c6976696e67` of the living-room node (node firmware 1.4.0).
The hub works with node 1.3.x (no gas characteristic: logged once at info, gas_mv = -1). MQTT `living_room` and
`/api/status` `living_room` gain `gas_mv`, `gas_alarm`, `gas_warmup`; a gas alarm publishes at once. Update order:
hub first (`make ota`), then the node (`make ota-node`). The RX140 node is the bathroom node (BME680).

## Hub 1.4.1 (MQTT drop-out fix)

Symptom (2026-12-20 15:23): MQTT `status` "offline" for ~5 min while the hub answered ping, then back by itself.
Cause: the MQTT TCP session died silently (no RST). Zephyr's MQTT library never treats an unanswered PINGREQ as dead
(`unacked_ping` is only counted) and the hub only learned about it when TCP gave up: 9 retransmissions with exponential
RTO = 3-5 min, while the broker's last will fired after 1.5x keepalive.
Fixes:
- `CONFIG_NET_TCP_RETRY_COUNT` 9 -> 6: a dead session makes the next publish fail after ~25 s; the MQTT thread then reconnects with
  backoff 2/4/8/16/30 s (was a flat 30 s plus a wait for the next 10 s tick).
- The MQTT thread drains all pending input each turn (was one packet per turn, so the 12 retained history parts after a connect
  and any PINGRESP behind them stayed unread for minutes), treats a PINGRESP missing for 15 s or a hard publish error as a dead session.
- wifi.c: re-checks every 5 s while "offline" and recovers when the link is up with an IPv4 address but the L4 event was lost
  (instead of waiting for the 5-min reboot); a reboot by wifi.c shows as `reset` = `wifi-offline` / `wifi-stuck` (LP RAM note).
- `/api/status` gains `mqtt_drops`, `mqtt_why` (1 poll error, 2 mqtt_input, 3 mqtt_live, 4 PINGRESP timeout, 5 publish), `mqtt_why_rc`,
  `mqtt_pings`, `mqtt_pongs`, `mqtt_age` (length of the last session, s), `mqtt_rx`.
Tried and rejected (public broker.hivemq.com): CONNECT keepalive 30 s, and an own PINGREQ every 25 s with keepalive 60 s. Both made
the broker drop the session every 15-40 s (POLLERR, or PINGRESP never arriving); keepalive 60 s without extra pings stays up. Wi-Fi power
save was left alone (BLE coexistence). The lux sentinel (node `0xFFFFFFFF` -> `living_room.lux` = -1) is in the hub since 1.3.14, unchanged.
Website: the live page keeps the last state in localStorage and paints it at once ("Cached data, updated X ago, connecting…") until the
broker delivers; mqtt.js is self-hosted; the MQTT connect starts before the page is built.
Rollback: `.claude-notes/rollback-web_app-1.3.24.signed.bin` (MCUboot also keeps the previous image in slot 1).

## Hub 1.5.4 + plant node 1.5.0 (power saving, connection, offline history; 2026-12-24)

Deployed over the air: the hub by mcumgr, the node 1.4.1 -> 1.5.0 through the hub (3 min 51 s; the BLE link dropped once
during the upload and it resumed at the same offset). An update *from* node 1.5.0 is not tested yet.
Test: 2 x 60 min without "offline", BLE loss (polled every 5 s) or MQTT drop, while the public broker was partly slow.

- Reset causes: `wifi-offline` (5 min without Wi-Fi), `wifi-stuck`, `mqtt-stuck` (15 min), `net-stuck` (no broker reached
  for 60 min, an internet outage looks the same).
- After a `wifi-*` reboot read `wifi.prev_reason`, `prev_fails`, `prev_fail_reason`, `prev_link` in `/api/status`
  **before** restarting the hub again; they are only kept for one boot.
- Broker trouble: `mqtt_connects`, `mqtt_fails`, `mqtt_fail_stage` (1 DNS, 2 TCP/TLS, 3 CONNACK), `mqtt_connack_ms`.
- `CONFIG_APP_BME_TEMP_OFFSET_CENTI=100` makes up for the board heating the BME688 1.0 C less. Check it again after any
  change to the board's heat (SCD40 mode, BLE sleep, CPU clock).
- The first start without stored slots is normal: the flash ring fills from then on. Host test:
  `gcc -Wall -Wextra -Isrc tests/hist_flash_test.c src/hist_flash.c -o /tmp/hf_test && /tmp/hf_test`.
- Way back: hub 1.4.4 and node 1.4.1 (`ready-*.signed.bin` in the private notes folder).
