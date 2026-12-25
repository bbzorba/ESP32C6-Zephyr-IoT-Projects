# Home system architecture

Brief overview of the whole home sensing system. Hub firmware internals:
[ARCHITECTURE.md](ARCHITECTURE.md). Build/flash/debug: [DEPLOYMENT.md](DEPLOYMENT.md).
Workspace: WSL `/home/bbzorba/work/ESP32/ESP32C6-Zephyr-IoT-Projects` (moved from `F:\dev` on 2026-12-15).
**Keep this file up to date when a node, sensor or link is added or changed.**

## Nodes

| Node | Hardware | Role | Sensors | Link to hub | Repo |
|---|---|---|---|---|---|
| Home Hub | ESP32-C6 DevKitC, Zephyr + MCUboot | Collects, serves, publishes | BME688, SCD40 (Bedroom, I2C0 GPIO6/7), die temp | — | ESP32C6-Zephyr-IoT-Projects `applications/web_app` |
| Living-room node | nRF54L15 DK, NCS/Zephyr + MCUboot | BLE peripheral `living-room-node` | TSL2591 light (I2C22 P1.12/P1.11, VIN on VDD); 6x HW390 soil moisture on VDD (S1 P1.13/AIN6, S6 P1.06/AIN2, S2-S5 ADS1115 AIN0-3 @0x48 on I2C22; N/A = 255 / -1) | BLE, LESC encrypted; heartbeat, lux, moisture every 60 s; **MQ-2 gas sensor on S6/P1.06 (AO via divider; node firmware 1.4.0)**: gas characteristic `a7c10005-1b2c-4d3e-8f90-6c6976696e67` (READ+NOTIFY, encrypted, 4 bytes: uint16 LE gas_mv, 0xFFFF = N/A; flags bit0 alarm, bit1 warm-up; reserved), notified every 60 s and at once on an alarm change; hub 1.4.0 subscribes optionally (node 1.3.x without it keeps working) (basak-plant-world-BLE 1.3.2: wired S2 Money Tree, S3 Peace Lily, S4 Monstera (mask 0x0E), S1 Snake Plant not wired (N/A); no console/logging in deployed builds (debug.conf); hub reads the link RSSI once a minute (living_room.rssi). 1.3.1: (light sensor missing -> lux sentinel 0xFFFFFFFF; hub reports lux -1 = N/A; per-header moisture calibration; was ble_plant_tracker): `CONFIG_APP_SAMPLE_INTERVAL_S`, TSL2591 powered down in between, LEDs off, hub link 400-500 ms interval / latency 3 / 8 s supervision timeout). OTA: mcumgr SMP over BLE (passkey-authenticated, 2nd connection) | nRF54L15-Zephyr-BLE-Projects `applications/basak-plant-world-BLE` |
| Living-room node, Wi-Fi variant (**planned, not deployed**) | nRF54L15 DK + ESP-01S (ESP8266, Espressif AT firmware over UART), NCS/Zephyr + MCUboot | Wi-Fi station, MQTT client (no BLE, no hub in the path) | same sensors as the BLE node; sensor I2C on I2C22 (P1.12/P1.11), S1 P1.13/AIN6, S6 P1.06/AIN2, S2-S5 ADS1115; ESP-01S on UARTE00 (TX P2.08, RX P2.10, RST P2.06), TLS runs on the nRF | Wi-Fi -> MQTT over TLS :8883 straight to the broker: retained `bbzorba/home-hub/v1/living_room/state` (JSON ts/fw/lux/moisture/rssi/uptime_s, every 60 s) and `.../living_room/status` (online, Last Will offline). Firmware basak-plant-world-WiFi 1.5.0, builds, untested on hardware (ESP-01S not yet connected). Replaces the BLE node + hub BLE central when deployed. | nRF54L15-Zephyr-BLE-Projects `applications/basak-plant-world-WiFi` |
| i.MX node (Drone/Rover) | NXP FRDM i.MX 8M Plus, Linux + ArduPilot on the M7 | Reports board metrics and MAVLink values (M7 online, GPS fix/satellites, altitude, attitude, battery, sensor health) | CPU temp, Wi-Fi, M7 via RPMsg | **Direct MQTT (since 2026-12-14):** publishes itself to broker.hivemq.com:8883 (TLS) `rover/state` every 60 s (~45 values), `rover/history` (24 h M7/health strips) every 5 min, `rover/status` online/LWT; the website prefers it. **Still also** HTTP POST `/api/node` every 60 s, `X-Hub-Token` (16 sensors max), hub keeps a 24 h M7/health history (1.3.17+); redundant now, to be dropped in hub fw 1.3.19 | Python `/usr/bin/home_hub_node` (systemd `home-hub-node`, Yocto image, FRDM-iMX8MPlus-Yocto `apps/home_hub_node`) |
| Bathroom node (study room node 2026-12-24 to 2026-12-25) | Renesas FPB-RX140 + ESP-01S (ESP8266 AT) + BME680 on a soldered stripboard shield (since 2026-12-25), Zephyr + MCUboot | Wi-Fi station, MQTT client (no hub in the path), powered over USB; measures every 60 s with the ESP-01S off, connects for about 9 s every 5 min or on a clear change (2.2.0), in between CPU in software standby (woken by the low power timer), LEDs off; keeps 24 h of 5 min averages in its data flash | BME680 (temperature, humidity, pressure) on software I2C, P17 SDA / P16 SCL, 0x77 | Wi-Fi -> MQTT over TLS :8883 straight to the broker: retained `bbzorba/home-hub/v1/bathroom/state` (JSON node/fw/uptime_s/ts/rssi/period_s/env, every 5 min or on a clear change), `.../bathroom/history` (24 h, 5 min averages), `.../bathroom/log` (console log as text), `.../bathroom/ota/cmd` + `ota/st` (encrypted firmware updates, MCUboot with rollback) and `.../bathroom/status` (online, Last Will offline). Hub is not involved. | Renesas-RX140-Zephyr-LP-Applications `applications/bathroom_node` |
| Study room node (since 2026-12-25) | BeagleBone Black (AM335x), own hardened Yocto Linux 0.2.0 on microSD with two system partitions, no sensors yet; watches the other nodes (24 h availability, internet outages; see the repo's ARCHITECTURE.md) (repo folder `BeagleBone_Black/BeagleBoneBlack-Yocto`) | Ethernet, `study_room/state` + `status` over MQTT/TLS (direct, no hub) | | | |
| Website | GitHub Pages | Public live page | — | MQTT over WSS (browser subscribes) | bbzorba.github.io `/live` |

## Block diagram

```mermaid
flowchart LR
    subgraph LAN["Home LAN"]
        BME["BME688 + SCD40<br/>(Bedroom)"] -- I2C0 --> HUB["ESP32-C6 Home Hub<br/>HTTP :80 · BLE central · MQTT client"]
        TSL["TSL2591 + 6x HW390 soil<br/>(ADS1115 for S2-S5)<br/>(Living room)"] -- "I2C22 / SAADC" --> NRF["nRF54L15 node<br/>BLE peripheral"]
        NRF -- "BLE GATT (encrypted)<br/>heartbeat + lux + moisture + MQ-2 gas" --> HUB
        IMX["i.MX 8M Plus node"] -- "HTTP POST /api/node<br/>X-Hub-Token (legacy relay)" --> HUB
        LANB["LAN browser"] -- "HTTP /api/* + X-Hub-Token" --> HUB
        PC["Dev PC (WSL)"] -- "POST /api/ota/open + token,<br/>then mcumgr UDP 1337 (OTA)<br/>USB/J-Link" --> HUB
        PC -- "J-Link USB<br/>BLE SMP OTA (passkey-paired, Windows)" --> NRF
        PC -- "POST /api/node-ota/*<br/>(token + OTA window)<br/>node image, 496 B chunks" --> HUB
        HUB -- "mcumgr SMP over BLE<br/>(passkey-paired, relay)" --> NRF
        PHONE["Phone<br/>nRF Connect Device Manager"] -- "BLE SMP OTA<br/>(passkey-paired)" --> NRF
    end
    HUB -- "MQTT over TLS :8883<br/>state every 60 s / history / status" --> BRK[("broker.hivemq.com")]
    NRFW["nRF54L15 + ESP-01S (ESP8266 AT)<br/>Wi-Fi node (planned, not deployed)"] -. "MQTT over TLS :8883<br/>living_room/state 60 s · living_room/status" .-> BRK
    IMX -- "MQTT over TLS :8883<br/>rover/state 60 s · rover/history 5 min · rover/status" --> BRK
    BATH["Bathroom node (BME680)<br/>RX140 + ESP-01S"] -- "MQTT over TLS :8883<br/>bathroom/state 5 min or on change · bathroom/history 5 min · bathroom/status (direct, no hub)" --> BRK
    STU["Study room node<br/>BeagleBone Black"] -- "Ethernet, MQTT over TLS :8883<br/>study_room/state · study_room/status" --> BRK
    BRK -- "state · bathroom/state<br/>(availability of the others)" --> STU
    BRK -- "WSS :8884" --> WEB["bbzorba.github.io/live<br/>Bedroom · Living room · Bathroom · Study room · Hub · 24 h charts"]
```

## Activity diagram (one 10 s hub cycle)

```mermaid
flowchart TD
    T([Sampler tick, every 10 s]) --> W[Feed watchdog]
    W --> S[Read BME688 / SCD40 / die temp, apply stored calibration offsets]
    S --> L[Take latest living-room BLE data<br/>online if data < 90 s old]
    L --> H[Add to 5-min history bucket; a finished bucket also goes to flash]
    H --> M{Wi-Fi + MQTT up?}
    M -- yes --> P[Publish state JSON if 60 s since the last<br/>+ history when a bucket closes]
    M -- no --> R["Reconnect with backoff 2..30 s<br/>dead session: publish fails (TCP gives up after ~25 s) or PINGRESP missing 15 s<br/>next broker address after a failure<br/>Wi-Fi driver restart after 75 s, reboot if Wi-Fi is offline 5 min"]
    P --> Q{LAN scan due?}
    R --> Q
    Q -- every 60 min, 10 min while the local page is open --> SC[Scan LAN devices]
    Q -- no --> T
    SC --> T

    subgraph ASYNC["Async on the hub"]
        B1[BLE: scan → connect → pair → subscribe] --> B2["Notify: heartbeat / lux / moisture / gas (optional) → cache<br/>gas alarm rising edge → WRN + publish at once"]
        B2 -. link lost .-> B1
        N1[HTTP POST /api/node] --> N2{Token OK?} -- yes --> N3[Store node report]
        N2 -- no --> N4[401 + failed-auth count / lockout]
    end
```

## Activity diagram (i.MX node, `home-hub-node`, every second)

```mermaid
flowchart TD
    A([Loop, 1 s]) --> B[Read MAVLink from bbz-mavlink-bridge 127.0.0.1:5760<br/>ArduPilot on the M7 via RPMsg]
    B --> C{every 5 s, clock NTP-synced?}
    C -- yes --> D[History sample: M7 answered? SYS_STATUS healthy?<br/>new 5-min slot: save history.json, mark history due]
    C -- no --> E
    D --> E{MQTT connected?<br/>paho thread reconnects 1..120 s}
    E -- yes --> F[rover/state if 60 s passed or just connected<br/>rover/history if due · all retained, QoS 1]
    E -- no --> G
    F --> G{60 s report due and HUB_TOKEN set?}
    G -- yes --> H[POST /api/node to the hub, legacy relay]
    G -- no --> A
    H --> A
```

## Activity diagram (bathroom node, RX140 + ESP-01S + BME680, measures every 60 s, reports every 5 min or on a clear change)

```mermaid
flowchart TD
    A([Report due]) --> B[Switch the ESP-01S on]
    B --> C{Wi-Fi, TLS, MQTT connected?}
    C -- no --> R[Wait 5..300 s, redo the broken layer<br/>ESP reset after 3 failures] --> C
    C -- yes --> D[Measure with the BME680]
    D --> E[Publish state, status online, log<br/>every 5 min: store the average in flash, publish history]
    E --> F{Update announced within 2 s?}
    F -- yes --> G[Receive it, restart on trial] --> A
    F -- no --> H[MQTT DISCONNECT, ESP-01S off]
    H --> S[Software standby for 60 s,<br/>low power timer wakes the CPU]
    S --> M[Measure, ESP-01S stays off]
    M --> N{5 min over, or changed by<br/>0.3 °C, 2 %RH or 1 hPa?}
    N -- no --> S
    N -- yes --> A
```

## Intervals and offline rule (hub 1.5.4, plant node 1.5.0)

| What | Value | Where |
|---|---|---|
| Hub sampler tick (sensors, 5-min history averages, watchdog, LAN scan schedule) | 10 s | `SAMPLE_PERIOD_S` (app.h) |
| MQTT `state` publish | 60 s (first tick after a reconnect: at once) | `CONFIG_APP_MQTT_STATE_INTERVAL_S` |
| MQTT `status` "online" repeat / keepalive / last will | 60 s / 60 s / broker fires "offline" after ~90 s | `ONLINE_EVERY_S`, `CONFIG_MQTT_KEEPALIVE` |
| Living-room node sample + notify (lux, moisture, heartbeat) | 60 s (BLE link stays up; on subscribe: at once) | nRF `CONFIG_APP_SAMPLE_INTERVAL_S` / `_HEARTBEAT_INTERVAL_S` |
| Node offline (living_room.online, `/api/nodes` online) | after 90 s without data; a BLE link silent 90 s is dropped and re-scanned | `CONFIG_APP_NODE_OFFLINE_S` |
| Live page: hub offline / living-room stale | after 90 s without a state message | `OFFLINE_S` in my_website `static/live.js` |
| BLE link hub - plant node | 400-500 ms interval, latency 0, 20 s supervision timeout; 60-100 ms during a node update | `LR_PARAM_LOW/FAST` (living_room_ble.c), `HUB_CONN_PARAM` (node) |
| SCD40 | low-power mode, one value every 30 s; none for 95 s = initialised again | `mode` in the overlay, `STALE_MS` (scd40.c) |
| Hub LAN scan | 60 min, 10 min while the local page is open | `CONFIG_APP_SCAN_IDLE_INTERVAL_MIN` / `_SCAN_INTERVAL_MIN` |
| Broker connect | TCP and TLS 10 s each, CONNACK 20 s, then the next address of the name | `CONNACK_WAIT_MS` (mqtt_pub.c) |
| Reboot if the MQTT thread hangs, or is connected without publishing (`mqtt-stuck`) | 15 min | `MQTT_STALL_S` (main.c) |
| Reboot if no broker is reached at all (`net-stuck`); a slow or refusing broker is no reason to reboot | 60 min | `NET_STALL_S` (main.c) |
| Hub: BME688 gas sensor (VOC, `env.gas_kohm`) | every 60 s, heater on for 150 ms | `GAS_PERIOD_S` in `src/bme688.c` |
| Bathroom node: gas sensor (VOC, `gas_kohm`) | off: the BME680 restarts when its gas heater draws current (sensor or module defective, tested 2026-12-25); with another sensor every 5 min | `CONFIG_APP_GAS`, `APP_GAS_S` |
| Bathroom node: measure / report | 60 s / 300 s or on a clear change; the live page shows it offline after 2 * `period_s` + 60 s = 11 min | `APP_SAMPLE_S`, `CONFIG_APP_PERIOD_S`; `bathStaleS()` in `static/live.js` |
| i.MX `rover/state` / `rover/history` | 60 s / every 5-min slot (both at once after a connect) | `STATE_S` in `/etc/default/home-hub-node` |
| Live page: i.MX node offline (own topic) | `ts` 150 s old | `currentRover()` in `static/live.js` |

The hub stays awake (mains-powered): HTTP API, BLE central and Wi-Fi stay responsive. Its status LED is off. BLE
controller sleep and CPU clock gating are off on purpose until a test over several days (Wi-Fi outage of 2026-12-24,
cause open).

**Values measured while offline** are not lost: every finished 5-min slot goes to the hub's flash
(`slot0_lpcore_partition`, 32 KB, 3.5 days) and is published after the next connect. After a restart the hub first
reads its retained history back, one series at a time, and publishes none before that is finished. Exception: after a
power cut without network the hub has no clock, so those readings are not stored.

## Security (summary)

Token header on all `/api/*` (fail closed, lockout after 5 failures); BLE link
encrypted (LESC); signed images only (MCUboot ECDSA P-256) with rollback;
living-room node: own MCUboot key (ED25519), signed images with rollback,
OTA over BLE only for a passkey-authenticated (LESC) bond; the hub relays node updates (`/api/node-ota/*`: token + OTA window, bounded chunks, never stored) (sensor reads stay
Just Works/encrypted for the hub);
MQTT over TLS 1.2 (CA pinned: Amazon Root CA 1, host name checked);
website CSP + SRI + payload validation; mcumgr (OTA, UDP 1337) only answers
inside an OTA window opened by token-authenticated `POST /api/ota/open` (5 min,
extended by each command) or within 5 min after boot (escape hatch). Open
items: the broker is public (anyone can read/publish the topics); mcumgr itself
is unencrypted and open to the LAN inside a window. Details:
`/mnt/f/dev/.claude-notes/hub-security-report.md`.

## Gas data flow (MQ-2 on the living-room plant node, hub 1.4.0)

Node (nRF54L15, MQ-2 AO on S6/P1.06) -> GATT characteristic `a7c10005-...` (60 s + on alarm change) -> hub
`living_room_ble.c` (optional characteristic, exactly 4 bytes else ignored; -1 = N/A) -> `living_room` object in
`<prefix>/state` (MQTT, retained) and `/api/status`: `gas_mv` (int, -1 = N/A/unknown/offline/stale), `gas_alarm`
(bool), `gas_warmup` (bool). A rising alarm edge is logged at WRN and publishes the state immediately. When the node
disconnects or is offline (>90 s) the values read -1/false like the other node values.
Example: `"living_room":{"online":true,"lux":120.0,"moisture":[-1,41,83,47,-1,-1],"gas_mv":420,"gas_alarm":false,"gas_warmup":false,"age_s":12,"rssi":-82}`
