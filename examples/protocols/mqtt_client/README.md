# Prime Smart Outlets (CCRCOWF2PK) — Tasmota-Compatible MQTTS Firmware

Standalone smart-plug firmware for the **Prime Smart Outlets (`CCRCOWF2PK`)** built around the Beken **BK7231N (`T2`)** Wi-Fi module on **TuyaOpen**. It implements Tasmota-compatible MQTT topics over **TLS 1.2 (ECDHE-ECDSA)**, local SNTP time synchronization for isolated IoT VLANs, hardware GPIO control, and a Tasmota-themed web portal with direct `_UG_.bin` Web OTA updates.

---

## Features

* **MQTTS (TLS 1.2) & Tasmota Protocol:** Connects to a local Mosquitto broker over TLS using a pinned ECDSA Root CA (`src/broker_ca.h`), auto-generates a unique device ID and DHCP Option 12 hostname from the last 4 bytes of the station MAC (`BK7231N-XXXXXXXX`), and implements standard `cmnd` / `stat` / `tele` topics.
* **Retained LWT & Availability:** Publishes retained `"Online"` / `"Offline"` Last Will messages on `tele/<client_id>/LWT` for reliable OpenHAB / Home Assistant availability tracking.
* **Isolated-VLAN SNTP Sync:** Queries your local NTP server directly over UDP port `123` to set the POSIX system clock for X.509 certificate validation without requiring WAN NTP access.
* **Tasmota-Style Web Portal (`port 80`):**
  * Dark-mode UI with live 1-second AJAX polling (`/status`), instant relay toggle, and an upper-right `MQTT TLS` status badge.
  * Persistent Key-Value (`tal_kv`) flash storage for MQTT Client ID/Username, MQTT Password (leave blank to disconnect), and optional HTTP Basic Authentication (`admin`, blank to disable).
  * Direct Web OTA flashing of TuyaOpen `*_UG_*.bin` packages and watchdog-backed device restart.

---

## Hardware Pinout (`CCRCOWF2PK` / BK7231N)

| Pin | Function | Electrical Behavior | Role |
| :--- | :--- | :--- | :--- |
| **P6** | Push Button | Input, internal pull-up (active-low) | Toggles relay on verified **50 ms release** |
| **P7** | Status LED (`WifiLED_n`) | Push-pull output (active-low) | **Blinking (250 ms):** Booting / Wi-Fi connecting or OTA active<br>**Solid ON:** Wi-Fi connected, connecting/waiting for MQTTS<br>**OFF:** Connected and healthy |
| **P8** | Relay | Push-pull output (active-high) | `HIGH` = ON, `LOW` = OFF |

---

## Configuration Before Building

### 1. Edit Network, Broker & NTP Settings (`src/examples_mqtt_client.c`)
Update the Wi-Fi credentials, Mosquitto broker host/port, and local SNTP server IP near the top of `src/examples_mqtt_client.c`:

```c
#define WIFI_SSID			"YOUR_WIFI_SSID"
#define WIFI_PASSWORD		"YOUR_WIFI_PASSWORD"

#define MQTT_BROKER_HOST	"YOUR_MQTT_BROKER_HOST"
#define MQTT_BROKER_PORT	8883

#define NTP_SERVER_IP		"YOUR_NTP_SERVER_IP"
```

### 2. Add Your Broker Root CA Certificate (`src/broker_ca.h`)
Create or edit `src/broker_ca.h` and paste your PEM-encoded ECDSA Root CA certificate (each line terminated with `\n`):

```c
#ifndef __BROKER_CA_H__
#define __BROKER_CA_H__

static const char *BROKER_ROOT_CA =
	"-----BEGIN CERTIFICATE-----\n"
	"Add ECC Certificate Here\n"
	"-----END CERTIFICATE-----\n"
;

#endif /* __BROKER_CA_H__ */
```

---

## MQTT Topics & Payloads

All topics use the configured Client ID (default `BK7231N-XXXXXXXX`):

### Subscribed Command Topics

| Topic | Accepted Payloads | Action |
| :--- | :--- | :--- |
| `cmnd/<client_id>/POWER` | `ON` / `1`, `OFF` / `0`, `TOGGLE` / `2`, or empty | Sets/toggles relay `P8` and publishes state |
| `cmnd/<client_id>/POWER1` | `ON` / `1`, `OFF` / `0`, `TOGGLE` / `2`, or empty | Alias for `POWER` |
| `cmnd/<client_id>/STATE` | *(any)* | Triggers immediate `tele/<client_id>/STATE` + `LWT` report |

### Published Status & Telemetry Topics

| Topic | QoS | Retain | Example Payload |
| :--- | :--- | :--- | :--- |
| `tele/<client_id>/LWT` | `1` | **Yes** | `Online` (or `Offline` via broker Last Will) |
| `stat/<client_id>/POWER` | `1` | No | `ON` or `OFF` |
| `stat/<client_id>/RESULT` | `1` | No | `{"POWER":"ON"}` |
| `tele/<client_id>/STATE` | `0` | No | `{"UptimeSec":3600,"Heap":75324,"POWER":"ON"}` |

---

## Building & Flashing

### Prerequisites
* TuyaOpen SDK (`v1.10.0`) configured for board **`T2`** (`BK7231N`)
* `src/libtls/port/tuya_tls_config.h` tuned for low-RAM ECDSA (`MBEDTLS_SSL_MAX_CONTENT_LEN 4096`, `MBEDTLS_SSL_MAX_FRAGMENT_LENGTH`, `MBEDTLS_ECP_DP_SECP256R1_ENABLED`)
* `src/tuya_cloud_service/protocol/mqtt/mqtt_client_wrapper.c` patched to configure `MQTT_Connect` Last Will (`tele/%s/LWT`) and retain `/LWT` publishes

### 1. Compile Firmware
```bash
cd ~/TuyaOpen/examples/protocols/mqtt_client
tos.py build
```
Build outputs are generated in `.build/bin/`:
* `mqtt_client_QIO_1.0.0.bin` — Full flash image for initial serial (UART) flashing
* `mqtt_client_UG_1.0.0.bin` — Tuya-wrapped OTA package for web upgrades

### 2. Initial Serial Flash (First Time Only)
Connect a 3.3 V USB-UART adapter to the BK7231N (`TX1`/`RX1`), pull `CEN` low briefly to enter bootloader mode, and run:
```bash
tos.py flash
```

### 3. Over-the-Air (Web OTA) Updates
1. Open `http://<device-ip>/` (or `http://bk7231n-xxxxxxxx.local`) in a browser.
2. Enter your MQTT username/password (and optional Web Admin password) under **MQTT & Web Configuration** and click **Save**.
3. Under **Firmware Upgrade**, choose `.build/bin/mqtt_client_UG_1.0.0.bin` and click **Start Upgrade**.
4. The status LED (`P7`) will blink during flash write, and the device will automatically reboot into the new firmware and reload the web UI after 10 seconds.

*(Alternatively, upload via `curl`:)*
```bash
curl -u admin:<web_password> \
  -F "firmware=@.build/bin/mqtt_client_UG_1.0.0.bin" \
  http://<device-ip>/ota
```
