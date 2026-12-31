#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "tuya_tls.h"
#include "tuya_cloud_types.h"
#include "mqtt_client_interface.h"
#include "tal_api.h"
#include "tal_wifi.h"
#include "tal_time_service.h"
#include "tal_kv.h"
#include "tal_thread.h"
#include "tkl_output.h"
#include "tkl_gpio.h"
#include "tkl_ota.h"
#include "tkl_watchdog.h"

#include "netmgr.h"
#if defined(ENABLE_WIFI) && (ENABLE_WIFI == 1)
#include "netconn_wifi.h"
#endif
#include "lwip/sockets.h"
#include "lwip/netif.h"

#include "broker_ca.h"

/* --- 1. Hardware Pin Mapping (BK7231N) --- */
#define PIN_BUTTON			TUYA_GPIO_NUM_6		/* P6: Push button (active-low, pull-up) */
#define PIN_WIFI_LED_N		TUYA_GPIO_NUM_7		/* P7: WifiLED_n (active-low) */
#define PIN_RELAY			TUYA_GPIO_NUM_8		/* P8: Relay (active-high) */

/* --- 2. Wi-Fi & Mosquitto Configuration --- */
#define MQTT_BROKER_HOST	"YOUR_MQTT_BROKER_HOST"
#define MQTT_BROKER_PORT	8883

#define NTP_SERVER_IP		"YOUR_NTP_SERVER_IP"
#define WEB_AUTH_USER		"admin"

#define KV_KEY_WIFI_SSID	"wifi_ssid"
#define KV_KEY_WIFI_PASS	"wifi_pass"
#define KV_KEY_MQTT_USER	"mqtt_user"
#define KV_KEY_MQTT_PASS	"mqtt_pass"
#define KV_KEY_WEB_PASS		"web_pass"

static char wifi_ssid[36]		= {0};
static char wifi_password[68]		= {0};
static char mqtt_client_id[32]		= {0};
static char mqtt_password[64]		= {0};
static char web_password[64]		= {0};
static char scan_opts[1024]		= {0};


static volatile bool ap_setup_mode	= false;

#define TELE_PERIOD_SEC		300

/* Tasmota-style dynamic topic buffers */
static char topic_cmnd_wildcard[64]	= {0};
static char topic_tele_lwt[64]		= {0};
static char topic_tele_state[64]	= {0};
static char topic_stat_power[64]	= {0};
static char topic_stat_result[64]	= {0};

static volatile bool creds_ready	= false;
static volatile bool wifi_connected	= false;
static volatile bool mqtt_connected	= false;
static volatile bool power_state	= false;
static volatile bool ota_in_progress	= false;

static void *mqtt_client_handle		= NULL;
static THREAD_HANDLE ty_app_thread	= NULL;

#define NTP_TIMESTAMP_DELTA	2208988800ULL	/* Seconds between 1900 and 1970 */

static bool sync_local_sntp(const char *ntp_ip)
{
	int sock = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock < 0)
		return false;

	struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
	lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	struct sockaddr_in srv = {
		.sin_family = AF_INET,
		.sin_port = lwip_htons(123),
		.sin_addr.s_addr = inet_addr(ntp_ip),
	};

	uint8_t pkt[48] = {0};
	pkt[0] = 0x1B;	/* LI = 0, VN = 3, Mode = 3 (Client) */

	if (lwip_sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
		lwip_close(sock);
		return false;
	}

	socklen_t slen = sizeof(srv);
	int r = lwip_recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&srv, &slen);
	lwip_close(sock);

	if (r < 48)
		return false;

	uint32_t secs_1900 = ((uint32_t)pkt[40] << 24) |
			     ((uint32_t)pkt[41] << 16) |
			     ((uint32_t)pkt[42] << 8)  |
			     ((uint32_t)pkt[43]);

	if (secs_1900 <= NTP_TIMESTAMP_DELTA)
		return false;

	TIME_T posix_sec = (TIME_T)(secs_1900 - NTP_TIMESTAMP_DELTA);
	tal_time_set_posix(posix_sec, 1);
	PR_INFO("SNTP synced from %s -> POSIX %u", ntp_ip, (unsigned int)posix_sec);
	return true;
}

/* --- 3. GPIO Hardware Helpers --- */
static void hw_gpio_init(void)
{
	TUYA_GPIO_BASE_CFG_T btn_cfg = {
		.mode = TUYA_GPIO_PULLUP,
		.direct = TUYA_GPIO_INPUT,
		.level = TUYA_GPIO_LEVEL_HIGH,
	};
	tkl_gpio_init(PIN_BUTTON, &btn_cfg);

	TUYA_GPIO_BASE_CFG_T led_cfg = {
		.mode = TUYA_GPIO_PUSH_PULL,
		.direct = TUYA_GPIO_OUTPUT,
		.level = TUYA_GPIO_LEVEL_HIGH,
	};
	tkl_gpio_init(PIN_WIFI_LED_N, &led_cfg);

	TUYA_GPIO_BASE_CFG_T relay_cfg = {
		.mode = TUYA_GPIO_PUSH_PULL,
		.direct = TUYA_GPIO_OUTPUT,
		.level = TUYA_GPIO_LEVEL_LOW,
	};
	tkl_gpio_init(PIN_RELAY, &relay_cfg);
}

static void set_relay_state(bool on)
{
	power_state = on;
	tkl_gpio_write(PIN_RELAY, on ? TUYA_GPIO_LEVEL_HIGH : TUYA_GPIO_LEVEL_LOW);
}

static void set_wifi_led(bool on)
{
	tkl_gpio_write(PIN_WIFI_LED_N, on ? TUYA_GPIO_LEVEL_LOW : TUYA_GPIO_LEVEL_HIGH);
}

/* --- 4. Tasmota Publish Helpers --- */
static void publish_tasmota_power_stat(void *client)
{
	if (!client || !mqtt_connected)
		return;

	const char *state_str = power_state ? "ON" : "OFF";
	char json_buf[64];
	int json_len = snprintf(json_buf, sizeof(json_buf), "{\"POWER\":\"%s\"}", state_str);

	mqtt_client_publish(client, topic_stat_power, (uint8_t *)state_str, strlen(state_str), MQTT_QOS_1);
	mqtt_client_publish(client, topic_stat_result, (uint8_t *)json_buf, json_len, MQTT_QOS_1);
}

static void publish_tasmota_tele_state(void *client)
{
	if (!client || !mqtt_connected)
		return;

	char tele_buf[160];
	uint32_t uptime_sec = (uint32_t)(tal_system_get_millisecond() / 1000);
	int free_heap = tal_system_get_free_heap_size();
	const char *state_str = power_state ? "ON" : "OFF";

	int len = snprintf(tele_buf, sizeof(tele_buf),
			   "{\"UptimeSec\":%u,\"Heap\":%d,\"POWER\":\"%s\"}",
			   uptime_sec, free_heap, state_str);

	mqtt_client_publish(client, topic_tele_state, (uint8_t *)tele_buf, len, MQTT_QOS_0);
}

/* --- 5. Helpers: MAC Default ID, Tasmota Topics & Form Decoding --- */
static void generate_default_client_id(void)
{
	NW_MAC_S mac = {0};
	if (tal_wifi_get_mac(WF_STATION, &mac) == OPRT_OK) {
		snprintf(mqtt_client_id, sizeof(mqtt_client_id),
			 "BK7231N-%02X%02X%02X%02X",
			 mac.mac[2], mac.mac[3], mac.mac[4], mac.mac[5]);
	} else {
		snprintf(mqtt_client_id, sizeof(mqtt_client_id), "BK7231N-00000000");
	}
}

static void build_tasmota_topics(void)
{
	snprintf(topic_cmnd_wildcard, sizeof(topic_cmnd_wildcard), "cmnd/%s/#", mqtt_client_id);
	snprintf(topic_tele_lwt, sizeof(topic_tele_lwt), "tele/%s/LWT", mqtt_client_id);
	snprintf(topic_tele_state, sizeof(topic_tele_state), "tele/%s/STATE", mqtt_client_id);
	snprintf(topic_stat_power, sizeof(topic_stat_power), "stat/%s/POWER", mqtt_client_id);
	snprintf(topic_stat_result, sizeof(topic_stat_result), "stat/%s/RESULT", mqtt_client_id);
}

static void url_decode(char *dst, const char *src, size_t dst_size)
{
	size_t i = 0;
	while (*src && i + 1 < dst_size) {
		if (*src == '%' && src[1] && src[2]) {
			char hex[3] = { src[1], src[2], '\0' };
			dst[i++] = (char)strtol(hex, NULL, 16);
			src += 3;
		} else if (*src == '+') {
			dst[i++] = ' ';
			src++;
		} else {
			dst[i++] = *src++;
		}
	}
	dst[i] = '\0';
}

static void parse_form_field(const char *body, const char *key, char *out, size_t out_size)
{
	char search[32];
	snprintf(search, sizeof(search), "%s=", key);
	const char *start = strstr(body, search);
	if (!start)
		return;

	start += strlen(search);
	const char *end = strchr(start, '&');
	size_t raw_len = end ? (size_t)(end - start) : strlen(start);

	char encoded[128] = {0};
	if (raw_len >= sizeof(encoded))
		raw_len = sizeof(encoded) - 1;
	memcpy(encoded, start, raw_len);
	encoded[raw_len] = '\0';

	url_decode(out, encoded, out_size);
}

/* --- 6. Web Server (Relay State + MQTT Credentials + OTA Upload) --- */
static const char HTML_REDIRECT[] =
	"HTTP/1.1 303 See Other\r\nLocation: /\r\nConnection: close\r\n\r\n";

static char status_msg[80] = "Booting...";

static const char HTML_PAGE_FMT[] =
	"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!DOCTYPE html><html><head><meta charset='utf-8'>"
	"<meta name='viewport' content='width=device-width,initial-scale=1'>"
	"<title>%s - TuyaOpen</title>"
	"<style>"
	"body{background:#252525;color:#eaeaea;font-family:verdana,sans-serif;text-align:center;margin:0;padding:12px}"
	".wrap{position:relative;max-width:340px;margin:0 auto;padding-top:18px;text-align:left}"
	".tls{position:absolute;top:0;right:0;display:%s;padding:1px 4px;font-size:.55em;font-weight:bold;color:#eaeaea;border:1px solid rgba(234,234,234,0.45);border-radius:5px;letter-spacing:.3px}"
	"h2,h3{text-align:center;margin:6px 0;font-weight:normal}"
	"h3{font-size:1em;color:#aaa;margin-bottom:14px}"
	".pwr{font-size:2.4em;font-weight:bold;text-align:center;margin:14px 0;color:%s}"
	"fieldset{border:1px solid #444;border-radius:5px;padding:12px;margin:14px 0;background:#1e1e1e}"
	"legend{color:#1fa3ec;font-weight:bold;padding:0 6px;font-size:.9em}"
	"label{display:block;font-size:.85em;margin-top:8px;color:#ccc}"
	"input{width:100%%;box-sizing:border-box;padding:8px;margin-top:4px;background:#333;color:#fff;border:1px solid #555;border-radius:4px}"
	"button{width:100%%;padding:11px;margin:8px 0 2px;border:0;border-radius:4px;background:#1fa3ec;color:#fff;font-size:1.05em;font-weight:bold;cursor:pointer}"
	"button:hover{background:#0e70a4}"
	".bred{background:#d43535}.bred:hover{background:#931f1f}"
	".st{font-size:.85em;color:#bbb;text-align:center;margin-bottom:6px}"
	".ft{text-align:center;font-size:.75em;color:#777;margin-top:14px}"
	"</style></head><body><div class='wrap'>"
	"<div id='tls' class='tls'>MQTT TLS</div>"
	"<h2>%s</h2><h3>TuyaOpen BK7231N</h3>"
	"<div id='pwr' class='pwr'>%s</div>"
	"<form method='POST' action='/toggle' onsubmit=\"fetch('/toggle',{method:'POST',credentials:'same-origin'}).then(()=>upd());return false;\">"
	"<button type='submit'>Toggle</button></form>"
	"<fieldset><legend>MQTT &amp; Web Configuration</legend>"
	"<div class='st'>Broker: " MQTT_BROKER_HOST ":8884<br>Status: <b id='st' style='color:#fff'>%s</b></div>"
	"<form method='POST' action='/save'>"
	"<label>Client ID / User</label>"
	"<input type='text' name='user' value='%s' required>"
	"<label>MQTT Password (blank = stop)</label>"
	"<input type='password' name='pass' value='%s'>"
	"<label>Web Password (" WEB_AUTH_USER ", blank = off)</label>"
	"<input type='password' name='wpass' value='%s'>"
	"<button type='submit'>Save</button></form></fieldset>"
	"<fieldset><legend>Firmware Upgrade</legend>"
	"<form method='POST' action='/ota' enctype='multipart/form-data' onsubmit='clearInterval(tmr)'>"
	"<input type='file' name='firmware' accept='.bin,.rbl' required>"
	"<button type='submit'>Start Upgrade</button></form></fieldset>"
	"<form method='POST' action='/reboot' onsubmit=\"return confirm('Confirm Restart?');\">"
	"<button type='submit' class='bred'>Restart</button></form>"
	"<div class='ft'>TuyaOpen MQTTS &bull; Built " __DATE__ " " __TIME__ "</div>"
	"</div><script>function upd(){fetch('/status',{credentials:'same-origin'}).then(r=>r.json()).then(d=>{"
	"let p=document.getElementById('pwr');p.textContent=d.power;"
	"p.style.color=d.power=='ON'?'#47c266':'#ffffff';"
	"document.getElementById('tls').style.display=d.mqtt?'inline-block':'none';"
	"document.getElementById('st').textContent=d.status;}).catch(()=>{});}"
	"let tmr=setInterval(upd,1000);</script></body></html>";

static const char HTML_OTA_OK[] =
	"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!DOCTYPE html><html><head><meta charset='utf-8'><meta http-equiv='refresh' content='10;url=/'>"
	"<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
	"<body style='background:#252525;color:#eaeaea;font-family:verdana,sans-serif;text-align:center;margin:40px auto;max-width:340px'>"
	"<h3 style='color:#47c266;font-weight:normal'>Upgrade Successful</h3>"
	"<p>Restarting into new firmware. Reloading in 10 seconds...</p>"
	"<a href='/' style='color:#1fa3ec'>Reload now</a></body></html>";

static const char HTML_OTA_ERR[] =
	"HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!DOCTYPE html><html><head><meta charset='utf-8'>"
	"<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
	"<body style='background:#252525;color:#eaeaea;font-family:verdana,sans-serif;text-align:center;margin:40px auto;max-width:340px'>"
	"<h3 style='color:#e05252;font-weight:normal'>Upgrade Failed</h3>"
	"<p>Upload a valid TuyaOpen _UG_.bin file.</p>"
	"<a href='/' style='color:#1fa3ec'>Main Menu</a></body></html>";

static const char HTML_REBOOTING[] =
	"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!DOCTYPE html><html><head><meta charset='utf-8'><meta http-equiv='refresh' content='6;url=/'>"
	"<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
	"<body style='background:#252525;color:#eaeaea;font-family:verdana,sans-serif;text-align:center;margin:40px auto;max-width:340px'>"
	"<h3 style='color:#1fa3ec;font-weight:normal'>Restarting...</h3>"
	"<p>Reloading page in 6 seconds.</p></body></html>";

/* Binary-safe search for \r\n\r\n inside a raw byte buffer */
static uint8_t *find_header_end(uint8_t *buf, size_t len)
{
	if (len < 4)
		return NULL;
	for (size_t i = 0; i <= len - 4; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' &&
		    buf[i + 2] == '\r' && buf[i + 3] == '\n') {
			return buf + i + 4;
		}
	}
	return NULL;
}

static void safe_device_reboot(void)
{
	/* 1. Stop Wi-Fi DMA so Beken soft-reset does not deadlock */
	// tal_wifi_station_disconnect(); // removed so disconnected doesn't write to flash?
	tal_system_sleep(200);

	/* 2. Arm a 1-second hardware watchdog as a guaranteed reset fallback */
	TUYA_WDOG_BASE_CFG_T wdog_cfg = { .interval_ms = 1000 };
	tkl_watchdog_init(&wdog_cfg);

	/* 3. Trigger system reset */
	tal_system_reset();
	while (1) {
		tal_system_sleep(100);
	}
}

static void handle_http_ota(int client_fd, char *first_buf, int first_len)
{
	/* Parse Content-Length so we know total POST body size */
	size_t content_len = 0;
	char *cl = strstr(first_buf, "Content-Length:");
	if (!cl)
		cl = strstr(first_buf, "content-length:");
	if (cl)
		content_len = (size_t)strtoul(cl + 15, NULL, 10);

	uint8_t *buf = (uint8_t *)first_buf;
	size_t total_in_buf = (size_t)first_len;
	const size_t buf_cap = 1280;

	/* 1. Find end of outer HTTP headers */
	uint8_t *http_body = find_header_end(buf, total_in_buf);
	while (!http_body && total_in_buf < buf_cap) {
		int r = lwip_recv(client_fd, buf + total_in_buf, buf_cap - total_in_buf, 0);
		if (r <= 0)
			break;
		total_in_buf += (size_t)r;
		http_body = find_header_end(buf, total_in_buf);
	}
	if (!http_body || content_len == 0) {
		lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
		return;
	}

	/* 2. Find end of multipart headers where raw _UG_.bin starts */
	size_t body_in_buf = total_in_buf - (size_t)(http_body - buf);
	uint8_t *file_start = find_header_end(http_body, body_in_buf);
	while (!file_start && total_in_buf < buf_cap) {
		int r = lwip_recv(client_fd, buf + total_in_buf, buf_cap - total_in_buf, 0);
		if (r <= 0)
			break;
		total_in_buf += (size_t)r;
		body_in_buf = total_in_buf - (size_t)(http_body - buf);
		file_start = find_header_end(http_body, body_in_buf);
	}
	if (!file_start) {
		PR_ERR("OTA: multipart boundary not found");
		lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
		return;
	}

	/* Calculate exact file size inside multipart body */
	size_t mp_header_len = (size_t)(file_start - http_body);
	uint8_t *line_end = (uint8_t *)memchr(http_body, '\r', mp_header_len);
	size_t boundary_len = line_end ? (size_t)(line_end - http_body) : 40;
	if (content_len <= mp_header_len + boundary_len + 6) {
		lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
		return;
	}
	size_t ug_total_size = content_len - mp_header_len - (boundary_len + 6);

	PR_INFO("OTA: Starting Tuya UG stream (%u bytes)...", (unsigned int)ug_total_size);
	if (tkl_ota_start_notify(ug_total_size, TUYA_OTA_FULL, TUYA_OTA_PATH_AIR) != OPRT_OK) {
		PR_ERR("OTA: tkl_ota_start_notify failed");
		lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
		return;
	}
	ota_in_progress = true;

	/* 3. Sliding window buffer (must hold >= 512 bytes for RT_IMG_WR_UNIT) */
	static uint8_t ota_win[1024];
	size_t win_len = total_in_buf - (size_t)(file_start - buf);
	if (win_len > ug_total_size)
		win_len = ug_total_size;
	if (win_len > sizeof(ota_win))
		win_len = sizeof(ota_win);

	memcpy(ota_win, file_start, win_len);
	size_t bytes_read = win_len;

	while (1) {
		if (win_len > 0) {
			uint32_t remain = 0;
			TUYA_OTA_DATA_T pack = {
				.total_len  = ug_total_size,
				.start_addr = 0,
				.offset     = 0,
				.data       = ota_win,
				.len        = win_len,
				.pri_data   = NULL,
			};

			if (tkl_ota_data_process(&pack, &remain) != OPRT_OK) {
				PR_ERR("OTA: tkl_ota_data_process failed (read %u/%u)",
				       (unsigned int)bytes_read, (unsigned int)ug_total_size);
				lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
				return;
			}

			/* Shift unconsumed remain_len bytes to front of sliding window */
			if (remain > 0 && remain < win_len) {
				memmove(ota_win, ota_win + (win_len - remain), remain);
			}
			win_len = remain;
		}

		if (bytes_read >= ug_total_size)
			break;

		size_t space = sizeof(ota_win) - win_len;
		size_t to_read = ug_total_size - bytes_read;
		if (to_read > space)
			to_read = space;

		int r = lwip_recv(client_fd, ota_win + win_len, to_read, 0);
		if (r <= 0) {
			PR_ERR("OTA: socket closed early at %u/%u",
			       (unsigned int)bytes_read, (unsigned int)ug_total_size);
			lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
			return;
		}
		win_len += (size_t)r;
		bytes_read += (size_t)r;
	}

	/* Drain trailing multipart boundary bytes */
	uint8_t drain[128];
	while (lwip_recv(client_fd, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}

	/* Pass FALSE so tkl_ota_end_notify verifies checksum & writes first 512B without resetting before HTTP reply */
	if (tkl_ota_end_notify(FALSE) == OPRT_OK) {
		PR_INFO("OTA verified! Sending HTTP 200 and rebooting...");
		lwip_send(client_fd, HTML_OTA_OK, strlen(HTML_OTA_OK), 0);
		lwip_close(client_fd);
		tal_system_sleep(1000);
		safe_device_reboot();
	} else {
		PR_ERR("OTA: checksum verification failed!");
		lwip_send(client_fd, HTML_OTA_ERR, strlen(HTML_OTA_ERR), 0);
	}
}

static const char HTTP_401_UNAUTH[] =
	"HTTP/1.1 401 Unauthorized\r\n"
	"WWW-Authenticate: Basic realm=\"BK7231N Control\"\r\n"
	"Content-Type: text/plain\r\n"
	"Connection: close\r\n\r\n"
	"401 Unauthorized";

static void base64_encode_str(char *dst, const char *src)
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t len = strlen(src);
	size_t i = 0, j = 0;

	while (i < len) {
		size_t rem = len - i;
		uint32_t a = (uint8_t)src[i++];
		uint32_t b = (rem > 1) ? (uint8_t)src[i++] : 0;
		uint32_t c = (rem > 2) ? (uint8_t)src[i++] : 0;
		uint32_t triple = (a << 16) | (b << 8) | c;

		dst[j++] = tbl[(triple >> 18) & 0x3F];
		dst[j++] = tbl[(triple >> 12) & 0x3F];
		dst[j++] = (rem > 1) ? tbl[(triple >> 6) & 0x3F] : '=';
		dst[j++] = (rem > 2) ? tbl[triple & 0x3F] : '=';
	}
	dst[j] = '\0';
}

static bool check_http_basic_auth(const char *req_headers)
{
	/* Authentication is disabled when web_password is blank */
	if (web_password[0] == '\0')
		return true;

	char raw[96];
	char b64[144];
	char expected_hdr[160];

	snprintf(raw, sizeof(raw), "%s:%s", WEB_AUTH_USER, web_password);
	base64_encode_str(b64, raw);
	snprintf(expected_hdr, sizeof(expected_hdr), "Basic %s", b64);

	const char *auth = strstr(req_headers, "Authorization:");
	if (!auth)
		auth = strstr(req_headers, "authorization:");
	if (!auth)
		return false;

	auth += 14;
	while (*auth == ' ' || *auth == '\t')
		auth++;

	return (strncmp(auth, expected_hdr, strlen(expected_hdr)) == 0);
}

static const char HTML_WIFI_SETUP_FMT[] =
	"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
	"<!DOCTYPE html><html><head><meta charset='utf-8'>"
	"<meta name='viewport' content='width=device-width,initial-scale=1'>"
	"<title>%s - Wi-Fi Setup</title>"
	"<style>"
	"body{background:#252525;color:#eaeaea;font-family:verdana,sans-serif;text-align:center;margin:0;padding:12px}"
	".wrap{max-width:340px;margin:0 auto;text-align:left}"
	"h2,h3{text-align:center;margin:6px 0;font-weight:normal}"
	"h3{font-size:1em;color:#aaa;margin-bottom:14px}"
	"fieldset{border:1px solid #444;border-radius:5px;padding:12px;margin:14px 0;background:#1e1e1e}"
	"legend{color:#1fa3ec;font-weight:bold;padding:0 6px;font-size:.9em}"
	"label{display:block;font-size:.85em;margin-top:8px;color:#ccc}"
	"select,input{width:100%%;box-sizing:border-box;padding:8px;margin-top:4px;background:#333;color:#fff;border:1px solid #555;border-radius:4px}"
	"button{width:100%%;padding:11px;margin:10px 0 2px;border:0;border-radius:4px;background:#1fa3ec;color:#fff;font-size:1.05em;font-weight:bold;cursor:pointer}"
	"button:hover{background:#0e70a4}"
	".bsec{background:#444}.bsec:hover{background:#555}"
	"</style></head><body><div class='wrap'>"
	"<h2>%s</h2><h3>Wi-Fi Configuration</h3>"
	"<fieldset><legend>Select Wi-Fi Network</legend>"
	"<form method='POST' action='/wifisave'>"
	"<label>Scanned Networks</label>"
	"<select onchange=\"document.getElementById('s').value=this.value\">"
	"<option value=''>-- Choose Network --</option>%s</select>"
	"<label>SSID</label>"
	"<input id='s' type='text' name='ssid' required>"
	"<label>Wi-Fi Password</label>"
	"<input type='password' name='wfpwd'>"
	"<button type='submit'>Save &amp; Connect</button></form>"
	"<form method='GET' action='/'><button type='submit' class='bsec'>Rescan Networks</button></form>"
	"</fieldset></div></body></html>";

static void build_wifi_scan_options(char *out, size_t out_size)
{
	AP_IF_S *ap_list = NULL;
	uint32_t ap_num = 0;
	size_t pos = 0;
	out[0] = '\0';

	if (tal_wifi_all_ap_scan(&ap_list, &ap_num) == OPRT_OK && ap_list && ap_num > 0) {
		uint32_t limit = ap_num > 15 ? 15 : ap_num;
		for (uint32_t i = 0; i < limit; i++) {
			if (ap_list[i].ssid[0] == '\0')
				continue;
			int n = snprintf(out + pos, out_size - pos,
					 "<option value='%s'>%s (%d dBm)</option>",
					 ap_list[i].ssid, ap_list[i].ssid, ap_list[i].rssi);
			if (n < 0 || (size_t)n >= out_size - pos)
				break;
			pos += (size_t)n;
		}
		tal_wifi_release_ap(ap_list);
	}
}

static void http_config_server_task(void *arg)
{
	int server_fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
	if (server_fd < 0) {
		PR_ERR("HTTP socket create failed");
		return;
	}

	int opt = 1;
	lwip_setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = lwip_htons(80),
		.sin_addr.s_addr = INADDR_ANY,
	};

	if (lwip_bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    lwip_listen(server_fd, 2) < 0) {
		PR_ERR("HTTP bind/listen failed");
		lwip_close(server_fd);
		return;
	}

	PR_INFO("Web Portal listening on port 80 (Client ID: %s)", mqtt_client_id);

	static char req_buf[1280];
	static char resp_buf[3584];

	while (1) {
		struct sockaddr_in client_addr;
		socklen_t addr_len = sizeof(client_addr);
		int client_fd = lwip_accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
		if (client_fd < 0) {
			tal_system_sleep(50);
			continue;
		}

		int len = lwip_recv(client_fd, req_buf, sizeof(req_buf) - 1, 0);
		if (len > 0) {
			req_buf[len] = '\0';

			/* Ensure full HTTP header block arrived before checking Authorization */
			while (!strstr(req_buf, "\r\n\r\n") && len < (int)sizeof(req_buf) - 1) {
				int extra = lwip_recv(client_fd, req_buf + len, sizeof(req_buf) - 1 - len, 0);
				if (extra <= 0)
					break;
				len += extra;
				req_buf[len] = '\0';
			}

			if (ap_setup_mode) {
				if (strncmp(req_buf, "POST /wifisave", 14) == 0) {
					char *body = strstr(req_buf, "\r\n\r\n");
					if (body) {
						body += 4;
						char new_ssid[36] = {0};
						char new_wfpwd[68] = {0};
						parse_form_field(body, "ssid", new_ssid, sizeof(new_ssid));
						parse_form_field(body, "wfpwd", new_wfpwd, sizeof(new_wfpwd));

						if (strlen(new_ssid) > 0) {
							tal_kv_set(KV_KEY_WIFI_SSID, (uint8_t *)new_ssid, strlen(new_ssid) + 1);
							tal_kv_set(KV_KEY_WIFI_PASS, (uint8_t *)new_wfpwd, strlen(new_wfpwd) + 1);
							PR_INFO("Saved Wi-Fi SSID [%s], rebooting...", new_ssid);
							lwip_send(client_fd, HTML_REBOOTING, strlen(HTML_REBOOTING), 0);
							lwip_close(client_fd);
							lwip_close(server_fd);
							tal_system_sleep(300);
							safe_device_reboot();
						}
					}
				}

				int resp_len = snprintf(resp_buf, sizeof(resp_buf), HTML_WIFI_SETUP_FMT,
							mqtt_client_id, mqtt_client_id, scan_opts);
				lwip_send(client_fd, resp_buf, resp_len, 0);
				lwip_close(client_fd);
				continue;
			}

			if (!check_http_basic_auth(req_buf)) {
				lwip_send(client_fd, HTTP_401_UNAUTH, strlen(HTTP_401_UNAUTH), 0);
				lwip_close(client_fd);
				continue;
			}

			if (strncmp(req_buf, "POST /ota", 9) == 0) {
				handle_http_ota(client_fd, req_buf, len);
				lwip_close(client_fd);
				continue;
			} else if (strncmp(req_buf, "POST /reboot", 12) == 0) {
				PR_INFO("Web UI reboot requested...");
				lwip_send(client_fd, HTML_REBOOTING, strlen(HTML_REBOOTING), 0);
				lwip_close(client_fd);
				lwip_close(server_fd);
				tal_system_sleep(300);
				safe_device_reboot();
			} else if (strncmp(req_buf, "POST /toggle", 12) == 0) {
				set_relay_state(!power_state);
				publish_tasmota_power_stat(mqtt_client_handle);
				lwip_send(client_fd, HTML_REDIRECT, strlen(HTML_REDIRECT), 0);
			} else if (strncmp(req_buf, "POST /save", 10) == 0) {
				char *body = strstr(req_buf, "\r\n\r\n");
				if (body) {
					body += 4;
					char new_pass[64] = {0};
					char new_wpass[64] = {0};
					parse_form_field(body, "user", mqtt_client_id, sizeof(mqtt_client_id));
					parse_form_field(body, "pass", new_pass, sizeof(new_pass));
					parse_form_field(body, "wpass", new_wpass, sizeof(new_wpass));

					if (strlen(mqtt_client_id) > 0) {
						tal_kv_set(KV_KEY_MQTT_USER, (uint8_t *)mqtt_client_id, strlen(mqtt_client_id) + 1);
					}

					/* Handle MQTT password */
					if (strlen(new_pass) == 0) {
						memset(mqtt_password, 0, sizeof(mqtt_password));
						tal_kv_del(KV_KEY_MQTT_PASS);
						creds_ready = false;
						snprintf(status_msg, sizeof(status_msg), "Stopped (blank password)");
					} else if (strcmp(new_pass, "****") != 0) {
						strncpy(mqtt_password, new_pass, sizeof(mqtt_password) - 1);
						tal_kv_set(KV_KEY_MQTT_PASS, (uint8_t *)mqtt_password, strlen(mqtt_password) + 1);
						creds_ready = true;
						snprintf(status_msg, sizeof(status_msg), "Credentials saved, connecting...");
					} else if (strlen(mqtt_password) > 0) {
						creds_ready = true;
						snprintf(status_msg, sizeof(status_msg), "Reconnecting as [%s]...", mqtt_client_id);
					}

					/* Handle Web Admin password */
					if (strlen(new_wpass) == 0) {
						memset(web_password, 0, sizeof(web_password));
						tal_kv_del(KV_KEY_WEB_PASS);
						PR_INFO("Web Admin password cleared (auth disabled)");
					} else if (strcmp(new_wpass, "****") != 0) {
						strncpy(web_password, new_wpass, sizeof(web_password) - 1);
						tal_kv_set(KV_KEY_WEB_PASS, (uint8_t *)web_password, strlen(web_password) + 1);
						PR_INFO("Saved new Web Admin password");
					}
				}
				lwip_send(client_fd, HTML_REDIRECT, strlen(HTML_REDIRECT), 0);
			} else if (strncmp(req_buf, "GET /status", 11) == 0) {
				int resp_len = snprintf(resp_buf, sizeof(resp_buf),
							"HTTP/1.1 200 OK\r\n"
							"Content-Type: application/json\r\n"
							"Cache-Control: no-store\r\n"
							"Connection: close\r\n\r\n"
							"{\"power\":\"%s\",\"status\":\"%s\",\"mqtt\":%s}",
							power_state ? "ON" : "OFF",
							status_msg,
							mqtt_connected ? "true" : "false");
				lwip_send(client_fd, resp_buf, resp_len, 0);
			} else {
				const char *tls_disp  = mqtt_connected ? "inline-block" : "none";
				const char *color     = power_state ? "#47c266" : "#ffffff";
				const char *state_txt = power_state ? "ON" : "OFF";
				const char *pass_mask = (strlen(mqtt_password) > 0) ? "****" : "";
				const char *web_mask  = (strlen(web_password) > 0)  ? "****" : "";

				int resp_len = snprintf(resp_buf, sizeof(resp_buf), HTML_PAGE_FMT,
							mqtt_client_id, /* 1: <title>%s */
							tls_disp,       /* 2: .tls display:%s */
							color,          /* 3: .pwr color:%s */
							mqtt_client_id, /* 4: <h2>%s</h2> */
							state_txt,      /* 5: <div id='pwr'>%s</div> */
							status_msg,     /* 6: <b id='st'>%s</b> */
							mqtt_client_id, /* 7: name='user' value='%s' */
							pass_mask,      /* 8: name='pass' value='%s' */
							web_mask);      /* 9: name='wpass' value='%s' */
				lwip_send(client_fd, resp_buf, resp_len, 0);
			}
		}
		lwip_close(client_fd);
	}
}

/* --- 7. Background Button & Status LED Task (P6 & P7) --- */
#define BUTTON_HOLD_RESET_MS	10000

static void button_and_led_task(void *arg)
{
	TUYA_GPIO_LEVEL_E stable_level = TUYA_GPIO_LEVEL_HIGH;
	TUYA_GPIO_LEVEL_E raw_last     = TUYA_GPIO_LEVEL_HIGH;
	SYS_TIME_T change_ms           = 0;
	SYS_TIME_T press_start_ms      = 0;
	SYS_TIME_T last_blink_ms       = 0;
	bool blink_state               = false;
	bool reset_triggered           = false;

	while (1) {
		TUYA_GPIO_LEVEL_E cur_level = TUYA_GPIO_LEVEL_HIGH;
		tkl_gpio_read(PIN_BUTTON, &cur_level);
		SYS_TIME_T now = tal_system_get_millisecond();

		/* 1. 50 ms stable-state debouncer */
		if (cur_level != raw_last) {
			raw_last = cur_level;
			change_ms = now;
		} else if (cur_level != stable_level && (now - change_ms) >= 50) {
			stable_level = cur_level;

			if (stable_level == TUYA_GPIO_LEVEL_LOW) {
				press_start_ms = now;
				reset_triggered = false;
			} else if (!reset_triggered) {
				/* Short press released (< 10s): toggle relay */
				set_relay_state(!power_state);
				PR_INFO("Button P6 released -> Relay P8 is now %s", power_state ? "ON" : "OFF");
				publish_tasmota_power_stat(mqtt_client_handle);
			}
		}

		/* 2. Check for 10-second continuous hold */
		if (stable_level == TUYA_GPIO_LEVEL_LOW && !reset_triggered &&
		    (now - press_start_ms) >= BUTTON_HOLD_RESET_MS) {
			reset_triggered = true;
			PR_WARN("Button P6 held for 10s -> Resetting settings to defaults!");

			/* Rapidly flash P7 5 times as visual confirmation */
			for (int i = 0; i < 10; i++) {
				set_wifi_led((i % 2) == 0);
				tal_system_sleep(100);
			}

			tal_kv_del(KV_KEY_MQTT_USER);
			tal_kv_del(KV_KEY_MQTT_PASS);
			tal_kv_del(KV_KEY_WEB_PASS);
			tal_kv_del(KV_KEY_WIFI_SSID);
			tal_kv_del(KV_KEY_WIFI_PASS);

			safe_device_reboot();
		}

		/* 3. P7 Abnormal Indicator */
		if (!wifi_connected || ota_in_progress) {
			if (now - last_blink_ms >= 250) {
				last_blink_ms = now;
				blink_state = !blink_state;
				set_wifi_led(blink_state);
			}
		} else if (!mqtt_connected) {
			set_wifi_led(true);
		} else {
			set_wifi_led(false);
		}

		tal_system_sleep(10);
	}
}

/* --- 8. Network & MQTT Callbacks --- */
static OPERATE_RET __link_status_cb(void *data)
{
	netmgr_status_e status = *(netmgr_status_e *)data;
	if (status == NETMGR_LINK_UP) {
		NW_IP_S ip = {0};
		tal_wifi_get_ip(WF_STATION, &ip);
		PR_INFO("Wi-Fi connected! Open http://%s/ for control, MQTT config & OTA", ip.ip);
		wifi_connected = true;
	} else {
		PR_WARN("Wi-Fi link down!");
		wifi_connected = false;
	}
	return OPRT_OK;
}

static void on_mqtt_connected(void *client, void *userdata)
{
	PR_INFO("MQTTS Connected as [%s] to %s:%d!", mqtt_client_id, MQTT_BROKER_HOST, MQTT_BROKER_PORT);
	mqtt_connected = true;

	mqtt_client_subscribe(client, topic_cmnd_wildcard, MQTT_QOS_1);
	mqtt_client_publish(client, topic_tele_lwt, (uint8_t *)"Online", 6, MQTT_QOS_1);
	publish_tasmota_power_stat(client);
	publish_tasmota_tele_state(client);
}

static void on_mqtt_disconnected(void *client, void *userdata)
{
	PR_WARN("MQTTS Disconnected");
	mqtt_connected = false;
}

static void on_mqtt_message(void *client, const uint16_t msgid, const mqtt_client_message_t *msg, void *userdata)
{
	char payload[64] = {0};
	size_t copy_len = msg->length < sizeof(payload) - 1 ? msg->length : sizeof(payload) - 1;
	memcpy(payload, msg->payload, copy_len);
	payload[copy_len] = '\0';

	PR_INFO("CMND [%s]: %s", msg->topic, payload);

	const char *cmd = strrchr(msg->topic, '/');
	if (!cmd)
		return;
	cmd++;

	if (strcasecmp(cmd, "POWER") == 0 || strcasecmp(cmd, "POWER1") == 0) {
		if (copy_len > 0) {
			if (strcasecmp(payload, "ON") == 0 || strcmp(payload, "1") == 0) {
				set_relay_state(true);
			} else if (strcasecmp(payload, "OFF") == 0 || strcmp(payload, "0") == 0) {
				set_relay_state(false);
			} else if (strcasecmp(payload, "TOGGLE") == 0 || strcmp(payload, "2") == 0) {
				set_relay_state(!power_state);
			}
		}
		publish_tasmota_power_stat(client);
	} else if (strcasecmp(cmd, "STATE") == 0) {
		publish_tasmota_tele_state(client);
	}
}

/* --- 9. Main Application Thread & Entry Point --- */
static void tuya_app_thread(void *arg)
{
	tal_log_init(TAL_LOG_LEVEL_DEBUG, 1024, (TAL_LOG_OUTPUT_CB)tkl_log_output);
	hw_gpio_init();

	tal_kv_init(&(tal_kv_cfg_t){
		.seed = "vmlkasdh93dlvlcy",
		.key  = "dflfuap134ddlduq",
	});
	tal_sw_timer_init();
	tal_workq_init();
	tuya_tls_init();
	tal_time_service_init();
	tal_event_subscribe(EVENT_LINK_STATUS_CHG, "mqtt_client", __link_status_cb, SUBSCRIBE_TYPE_NORMAL);

	THREAD_HANDLE io_thread = NULL;
	THREAD_CFG_T io_cfg = {
		.thrdname = "gpio_io",
		.priority = THREAD_PRIO_2,
		.stackDepth = 2048,
	};
	tal_thread_create_and_start(&io_thread, NULL, NULL, button_and_led_task, NULL, &io_cfg);

#if defined(ENABLE_LIBLWIP) && (ENABLE_LIBLWIP == 1)
	TUYA_LwIP_Init();
#endif

	generate_default_client_id();

	uint8_t *saved_ssid = NULL, *saved_wfpwd = NULL;
	size_t ssid_len = 0, wfpwd_len = 0;
	if (tal_kv_get(KV_KEY_WIFI_SSID, &saved_ssid, &ssid_len) == OPRT_OK && saved_ssid && ssid_len > 1) {
		strncpy(wifi_ssid, (char *)saved_ssid, sizeof(wifi_ssid) - 1);
		tal_kv_free(saved_ssid);
	}
	if (tal_kv_get(KV_KEY_WIFI_PASS, &saved_wfpwd, &wfpwd_len) == OPRT_OK && saved_wfpwd && wfpwd_len > 0) {
		strncpy(wifi_password, (char *)saved_wfpwd, sizeof(wifi_password) - 1);
		tal_kv_free(saved_wfpwd);
	}

	if (strlen(wifi_ssid) == 0) {
		ap_setup_mode = true;

		/* 1. Scan nearby networks in STA mode before starting SoftAP */
		tal_wifi_set_work_mode(WWM_STATION);
		build_wifi_scan_options(scan_opts, sizeof(scan_opts));

		/* 2. Start SoftAP with valid beacon interval (ms_interval = 100) */
		WF_AP_CFG_IF_S ap_cfg = {0};
		strncpy(ap_cfg.ip.ip, "192.168.176.1", sizeof(ap_cfg.ip.ip) - 1);
		strncpy(ap_cfg.ip.gw, "192.168.176.1", sizeof(ap_cfg.ip.gw) - 1);
		strncpy(ap_cfg.ip.mask, "255.255.255.0", sizeof(ap_cfg.ip.mask) - 1);
		strncpy((char *)ap_cfg.ssid, mqtt_client_id, sizeof(ap_cfg.ssid) - 1);
		ap_cfg.s_len = strlen((char *)ap_cfg.ssid);
		ap_cfg.md = WAAM_OPEN;
		ap_cfg.chan = 6;
		ap_cfg.max_conn = 2;
		ap_cfg.ms_interval = 100;

		tal_wifi_set_work_mode(WWM_SOFTAP);
		OPERATE_RET ap_rt = tal_wifi_ap_start(&ap_cfg);
		PR_INFO("First boot: SoftAP [%s] start rt=%d at http://192.168.4.1", mqtt_client_id, ap_rt);

		THREAD_HANDLE http_thread = NULL;
		THREAD_CFG_T thread_cfg = {
			.thrdname = "http_cfg",
			.priority = THREAD_PRIO_2,
			.stackDepth = 1024 * 8,
		};
		tal_thread_create_and_start(&http_thread, NULL, NULL, http_config_server_task, NULL, &thread_cfg);

		while (1) {
			tal_system_sleep(1000);
		}
	}

	netmgr_init(NETCONN_WIFI);
	tal_wifi_lp_disable();

	uint8_t *saved_user = NULL, *saved_pass = NULL;
	size_t user_len = 0, pass_len = 0;

	if (tal_kv_get(KV_KEY_MQTT_USER, &saved_user, &user_len) == OPRT_OK && saved_user && user_len > 1) {
		strncpy(mqtt_client_id, (char *)saved_user, sizeof(mqtt_client_id) - 1);
		tal_kv_free(saved_user);
	}

	if (tal_kv_get(KV_KEY_MQTT_PASS, &saved_pass, &pass_len) == OPRT_OK && saved_pass && pass_len > 1) {
		strncpy(mqtt_password, (char *)saved_pass, sizeof(mqtt_password) - 1);
		tal_kv_free(saved_pass);
		creds_ready = true;
		PR_INFO("Loaded saved credentials for [%s] from flash", mqtt_client_id);
	}

	uint8_t *saved_web = NULL;
	size_t web_len = 0;
	if (tal_kv_get(KV_KEY_WEB_PASS, &saved_web, &web_len) == OPRT_OK && saved_web && web_len > 1) {
		strncpy(web_password, (char *)saved_web, sizeof(web_password) - 1);
		tal_kv_free(saved_web);
		PR_INFO("Loaded saved Web Admin password from flash");
	}

	/* Set DHCP Option 12 hostname to mqtt_client_id (e.g., BK7231N-785B36) */
	if (netif_default != NULL) {
		netif_set_hostname(netif_default, mqtt_client_id);
	}

	netconn_wifi_info_t wifi_info = {0};
	strcpy(wifi_info.ssid, wifi_ssid);
	strcpy(wifi_info.pswd, wifi_password);
	netmgr_conn_set(NETCONN_WIFI, NETCONN_CMD_SSID_PSWD, &wifi_info);

	uint32_t wait_ms = 0;
	while (!wifi_connected) {
		tal_system_sleep(500);
		wait_ms += 500;
		if (wait_ms >= 15000) {
			PR_WARN("Wi-Fi association timeout, retrying...");
			netmgr_conn_set(NETCONN_WIFI, NETCONN_CMD_SSID_PSWD, &wifi_info);
			wait_ms = 0;
		}
	}

	THREAD_HANDLE http_thread = NULL;
	THREAD_CFG_T thread_cfg = {
		.thrdname = "http_cfg",
		.priority = THREAD_PRIO_2,
		.stackDepth = 1024 * 8,
	};
	tal_thread_create_and_start(&http_thread, NULL, NULL, http_config_server_task, NULL, &thread_cfg);

	while (1) {
		if (ota_in_progress) {
			tal_system_sleep(500);
			continue;
		}

		if (!creds_ready || strlen(mqtt_password) == 0) {
			if (mqtt_client_handle != NULL) {
				mqtt_client_disconnect(mqtt_client_handle);
				mqtt_client_deinit(mqtt_client_handle);
				mqtt_client_handle = NULL;
				mqtt_connected = false;
			}
			snprintf(status_msg, sizeof(status_msg), "Stopped (enter password)");
			tal_system_sleep(500);
			continue;
		}

		build_tasmota_topics();

		static bool time_synced = false;
		if (!time_synced) {
			snprintf(status_msg, sizeof(status_msg), "Syncing SNTP (%s)...", NTP_SERVER_IP);
			if (!sync_local_sntp(NTP_SERVER_IP)) {
				snprintf(status_msg, sizeof(status_msg), "SNTP timeout (%s), retrying...", NTP_SERVER_IP);
				tal_system_sleep(2000);
				continue;
			}
			time_synced = true;
		}

		snprintf(status_msg, sizeof(status_msg), "Connecting MQTTS (heap=%d)...",
			 tal_system_get_free_heap_size());

		mqtt_client_handle = mqtt_client_new();
		const mqtt_client_config_t mqtt_cfg = {
			.cacert		 = (uint8_t *)BROKER_ROOT_CA,
			.cacert_len	 = strlen(BROKER_ROOT_CA) + 1,
			.host		 = MQTT_BROKER_HOST,
			.port		 = MQTT_BROKER_PORT,
			.clientid	 = mqtt_client_id,
			.username	 = mqtt_client_id,
			.password	 = mqtt_password,
			.keepalive	 = 60,
			.timeout_ms	 = 10000,
			.on_connected	 = on_mqtt_connected,
			.on_disconnected = on_mqtt_disconnected,
			.on_message	 = on_mqtt_message,
			.userdata	 = NULL,
		};

		int rt = mqtt_client_init(mqtt_client_handle, &mqtt_cfg);
		if (rt == MQTT_STATUS_SUCCESS) {
			rt = mqtt_client_connect(mqtt_client_handle);
		}

		if (rt == MQTT_STATUS_SUCCESS) {
			snprintf(status_msg, sizeof(status_msg), "Connected as [%s]", mqtt_client_id);
			SYS_TIME_T last_tele_ms = tal_system_get_millisecond();

			while (creds_ready && mqtt_connected && !ota_in_progress) {
				mqtt_client_yield(mqtt_client_handle);

				if (tal_system_get_millisecond() - last_tele_ms >= (TELE_PERIOD_SEC * 1000)) {
					publish_tasmota_tele_state(mqtt_client_handle);
					last_tele_ms = tal_system_get_millisecond();
				}

				tal_system_sleep(50);
			}
		} else {
			snprintf(status_msg, sizeof(status_msg), "Connect failed (rt=%d, heap=%d)",
				 rt, tal_system_get_free_heap_size());
			PR_ERR("%s", status_msg);
		}

		/* Clean up handle before retrying or stopping */
		if (mqtt_client_handle != NULL) {
			mqtt_client_disconnect(mqtt_client_handle);
			mqtt_client_deinit(mqtt_client_handle);
			mqtt_client_handle = NULL;
			mqtt_connected = false;
		}
		tal_system_sleep(3000);
	}
	tal_thread_delete(ty_app_thread);
	ty_app_thread = NULL;
}

void tuya_app_main(void)
{
	THREAD_CFG_T thrd_param = {0};
	thrd_param.stackDepth = 1024 * 10;
	thrd_param.priority = THREAD_PRIO_1;
	thrd_param.thrdname = "tuya_app_main";
	tal_thread_create_and_start(&ty_app_thread, NULL, NULL, tuya_app_thread, NULL, &thrd_param);
}
