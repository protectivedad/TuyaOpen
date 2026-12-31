# Prime Smart Outlets (CCRCOWF2PK) — Tasmota-Compatible MQTTS Firmware

Standalone smart-plug firmware for the **Prime Smart Outlets (`CCRCOWF2PK`)** built around the Beken **BK7231N (`T2`)** Wi-Fi module on **TuyaOpen**. It implements Tasmota-compatible MQTT topics over **TLS 1.2 (ECDHE-ECDSA)**, a first-boot SoftAP Wi-Fi provisioning portal, local SNTP time synchronization for isolated IoT VLANs, hardware GPIO control with a 10-second button factory reset, and a Tasmota-themed web portal with direct `_UG_.bin` Web OTA updates.

---

## Features

* **First-Boot SoftAP Wi-Fi Setup:** On initial boot (or after a 10-second button reset), broadcasts an open access point named **`BK7231N-XXXXXXXX`** at `http://192.168.176` with a Tasmota-styled Wi-Fi network scanner and password form.
* **MQTTS (TLS 1.2) & Tasmota Protocol:** Connects to a local Mosquitto broker over TLS (`port 8884`) using a pinned ECDSA Root CA (`src/broker_ca.h`), auto-generates a unique device ID and DHCP Option 12 hostname from the last 4 bytes of the station MAC (`BK7231N-XXXXXXXX`), and implements standard `cmnd` / `stat` / `tele` topics.
* **Retained LWT & Availability:** Publishes retained `"Online"` / `"Offline"` Last Will messages on `tele/<client_id>/LWT` (refreshed on connect and periodic telemetry ticks) for reliable OpenHAB / Home Assistant availability tracking.
* **Isolated-VLAN SNTP Sync:** Queries your local NTP server directly over UDP port `123` to set the POSIX system clock for X.509 certificate validation without requiring WAN NTP access.
* **10-Second Button Factory Reset:** Holding the physical button (`P6`) for 10 seconds flashes the status LED 5 times, wipes saved Wi-Fi, MQTT, and Web Admin credentials from flash, and reboots back into SoftAP setup mode.
* **Tasmota-Style Web Portal (`port 80`):**
  * Dark-mode UI with live 1-second AJAX polling (`/status`), instant relay toggle, and an upper-right `MQTT TLS` status badge.
  * Persistent Key-Value (`tal_kv`) flash storage for MQTT Client ID/Username, MQTT Password (leave blank to disconnect), and optional HTTP Basic Authentication (`admin`, blank to disable).
  * Direct Web OTA flashing of TuyaOpen `*_UG_*.bin` packages and watchdog-backed device restart.

---

## Hardware Pinout (`CCRCOWF2PK` / BK7231N)

| Pin | Function | Electrical Behavior | Role |
| :--- | :--- | :--- | :--- |
| **P6** | Push Button | Input, internal pull-up (active-low) | **Short press (50 ms verified release):** Toggles relay `P8`<br>**Hold 10 seconds:** Flashes LED 5×, wipes all saved settings, and reboots into SoftAP setup mode |
| **P7** | Status LED (`WifiLED_n`) | Push-pull output (active-low) | **Blinking (250 ms):** Booting / Wi-Fi connecting, SoftAP setup, or OTA active<br>**Solid ON:** Wi-Fi connected, connecting/waiting for MQTTS<br>**OFF:** Connected and healthy |
| **P8** | Relay | Push-pull output (active-high) | `HIGH` = ON, `LOW` = OFF |

---

## Configuration Before Building

### 1. Edit Broker & NTP Settings (`src/examples_mqtt_client.c`)
Wi-Fi SSID and password are configured at runtime via the SoftAP portal, while the MQTT broker host/port and local SNTP server IP are defined near the top of `src/examples_mqtt_client.c`:

```c
#define MQTT_BROKER_HOST	"YOUR_MQTT_BROKER_HOST"
#define MQTT_BROKER_PORT	8884

#define NTP_SERVER_IP		"YOUR_NTP_SERVER_IP"
#define WEB_AUTH_USER		"admin"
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

### 3. Increment Firmware Version (`app_default.config`)
To bump the version number (e.g., to `1.1.0`) for output `.bin` filenames:
```bash
echo 'CONFIG_PROJECT_VERSION="1.1.0"' >> app_default.config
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

## OpenHAB Configuration (`primeplug.things` & `primeplug.items`)

Requires the **MQTT Binding** and **JSONPath Transformation** add-ons. Replace `mqtt:broker:mosquitto` if your MQTT Broker Bridge uses a different UID.

### `things/primeplug.things`
```java
Thing mqtt:topic:mosquitto:BK7231N_B9785B36 "Prime Smart Outlet (BK7231N-B9785B36)" (mqtt:broker:mosquitto) [
    availabilityTopic="tele/BK7231N-B9785B36/LWT",
    payloadAvailable="Online",
    payloadNotAvailable="Offline"
] {
    Channels:
        Type switch : power "Power" [
            stateTopic="stat/BK7231N-B9785B36/POWER",
            commandTopic="cmnd/BK7231N-B9785B36/POWER",
            on="ON",
            off="OFF"
        ]
        Type number : uptime "Uptime" [
            stateTopic="tele/BK7231N-B9785B36/STATE",
            transformationPattern="JSONPATH:$.UptimeSec"
        ]
        Type number : heap "Free Heap" [
            stateTopic="tele/BK7231N-B9785B36/STATE",
            transformationPattern="JSONPATH:$.Heap"
        ]
}

Thing mqtt:topic:mosquitto:BK7231N_B977F3B9 "Prime Smart Outlet (BK7231N-B977F3B9)" (mqtt:broker:mosquitto) [
    availabilityTopic="tele/BK7231N-B977F3B9/LWT",
    payloadAvailable="Online",
    payloadNotAvailable="Offline"
] {
    Channels:
        Type switch : power "Power" [
            stateTopic="stat/BK7231N-B977F3B9/POWER",
            commandTopic="cmnd/BK7231N-B977F3B9/POWER",
            on="ON",
            off="OFF"
        ]
        Type number : uptime "Uptime" [
            stateTopic="tele/BK7231N-B977F3B9/STATE",
            transformationPattern="JSONPATH:$.UptimeSec"
        ]
        Type number : heap "Free Heap" [
            stateTopic="tele/BK7231N-B977F3B9/STATE",
            transformationPattern="JSONPATH:$.Heap"
        ]
}
```

### `items/primeplug.items`
```java
Group gPrimePlugs "Prime Smart Outlets" <poweroutlet>

// BK7231N-B9785B36
Switch PrimePlug_B9785B36_Power  "Prime Plug B9785B36"              <poweroutlet> (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B9785B36:power" }
Number PrimePlug_B9785B36_Uptime "Prime Plug B9785B36 Uptime [%d s]" <time>       (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B9785B36:uptime" }
Number PrimePlug_B9785B36_Heap   "Prime Plug B9785B36 Heap [%d B]"   <memory>     (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B9785B36:heap" }

// BK7231N-B977F3B9
Switch PrimePlug_B977F3B9_Power  "Prime Plug B977F3B9"              <poweroutlet> (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B977F3B9:power" }
Number PrimePlug_B977F3B9_Uptime "Prime Plug B977F3B9 Uptime [%d s]" <time>       (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B977F3B9:uptime" }
Number PrimePlug_B977F3B9_Heap   "Prime Plug B977F3B9 Heap [%d B]"   <memory>     (gPrimePlugs) { channel="mqtt:topic:mosquitto:BK7231N_B977F3B9:heap" }
```

---

## Building, Flashing & First-Boot Setup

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
* `mqtt_client_QIO_<version>.bin` — Full flash image for initial serial (UART) flashing
* `mqtt_client_UG_<version>.bin` — Tuya-wrapped OTA package for web upgrades

### 2. Initial Serial Flash (UART / BK7231 GUI Flash Tool)
Connect a **3.3 V** USB-UART adapter (`3V3`, `GND`, `TX -> RX1`, `RX -> TX1`), pull `CEN` low briefly when prompted to enter bootloader mode, and either:
* Run `tos.py flash` from TuyaOpen, **or**
* In **BK7231 GUI Flash Tool**, select chip **`BK7231N`**, load **`mqtt_client_QIO_<version>.bin`** at start address **`0x000000`**, and click **Write Flash**.

### 3. First-Boot Wi-Fi & MQTT Provisioning
1. On initial boot, the plug creates an open Wi-Fi network named **`BK7231N-XXXXXXXX`**.
2. Connect to **`BK7231N-XXXXXXXX`** and open **`http://192.168.176`** in a browser.
3. Choose your Wi-Fi network from the scanned dropdown (or type the SSID), enter your Wi-Fi password, and click **Save & Connect**.
4. Once connected to your LAN, open `http://<device-ip>/` (or `http://bk7231n-xxxxxxxx.local`), enter your MQTT password (and optional Web Admin password), and click **Save**.

### 4. Over-the-Air (Web OTA) Updates
1. Open `http://<device-ip>/` in a browser.
2. Under **Firmware Upgrade**, choose `.build/bin/mqtt_client_UG_<version>.bin` and click **Start Upgrade**.
3. The status LED (`P7`) will blink during flash write, and the device will automatically reboot into the new firmware and reload the web UI after 10 seconds.

*(Alternatively, upload via `curl`:)*
```bash
curl -u admin:<web_password> \
  -F "firmware=@.build/bin/mqtt_client_UG_<version>.bin" \
  http://<device-ip>/ota
```
