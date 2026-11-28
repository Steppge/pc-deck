// Home network and NTP time of the Big-Deck, see wlan.h. The connection handling follows wlan.cpp of the display
// project (settling time of the ESP32-C6, quick retries after the first refused login), without the rest.

#include <WiFi.h>
#include <Preferences.h>
#include <time.h>
#include "wlan.h"
#include "pins.h"

#ifndef WIFI_TX_QDBM
#define WIFI_TX_QDBM    0
#endif

// The WiFi chip needs a moment after a disconnect: a connection started at once was sometimes lost with the
// co-processor. So it starts WIFI_SETTLE_MS later, and a try that hangs WIFI_RETRY_MS starts again.
#define WIFI_SETTLE_MS  1000
#define WIFI_RETRY_MS   15000
#define WIFI_BOOT_MS    1000        // the first connection WIFI_BOOT_MS after the end of setup()
#define TIME_RESYNC_MS  (12UL * 3600 * 1000)

wifi_cfg_t wifi_cfg = {};

static Preferences prefs;
static wifi_state_t state = Wifi_Off;
static bool board_ready = false;
static bool scanning = false, scan_failed = false, scan_paused = false, scan_print = false;
static volatile uint8_t fail_reason = 0;    // last disconnect reason (esp_wifi), 0 = none
static char ip[16] = "";
static char host[33] = WIFI_HOST_DEFAULT;
static bool begin_pending = false;
static uint8_t fast_tries = 0;
static uint32_t begin_at = 0, connecting_since = 0, boot_end = 0, time_next = 0;
static int scan_n = 0;
static char scan_ssid[WIFI_SCAN_MAX][33];

static void board_init_once (void)
{
    if(!board_ready) {
        board_ready = true;
        wifi_board_init();
    }
}

// The radio is only switched off when WiFi is turned off: off and on again right away fails with the
// co-processor, its RPC link is not up again yet.
static void start (void)
{
    if(!wifi_cfg.enabled || !*wifi_cfg.ssid) {
        if(board_ready) {
            WiFi.disconnect(true);
            WiFi.mode(WIFI_OFF);
        }
        state = Wifi_Off;
        begin_pending = false;
        return;
    }

    board_init_once();
    if(WiFi.getMode() == WIFI_STA)
        WiFi.disconnect();
    else
        WiFi.mode(WIFI_STA);
    state = Wifi_Connecting;
    fail_reason = 0;
    scan_paused = false;
    fast_tries = 0;
    begin_pending = true;
    begin_at = millis();
}

static void begin_now (void)
{
    if(WIFI_TX_QDBM)
        WiFi.setTxPower((wifi_power_t)WIFI_TX_QDBM);     // after WiFi.mode(), before connecting
    begin_pending = false;
    connecting_since = millis();
    WiFi.setHostname(host);
    WiFi.setSleep(false);       // short response times for the app
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifi_cfg.ssid, wifi_cfg.pass);
}

void wifi_begin (void)
{
    prefs.begin("bdwifi", false);
    if(prefs.isKey("cfg") && prefs.getBytesLength("cfg") == sizeof(wifi_cfg))
        prefs.getBytes("cfg", &wifi_cfg, sizeof(wifi_cfg));
    else {
        // first start: the home network of the CNC firmware, read only
        Preferences cnc;
        if(cnc.begin("wifi", true)) {
            if(cnc.isKey("cfg") && cnc.getBytesLength("cfg") == sizeof(wifi_cfg)) {
                cnc.getBytes("cfg", &wifi_cfg, sizeof(wifi_cfg));
                wifi_cfg.enabled = *wifi_cfg.ssid != '\0';
                Serial.printf("WiFi: home network '%s' taken from the CNC firmware\n", wifi_cfg.ssid);
            }
            cnc.end();
        }
        prefs.putBytes("cfg", &wifi_cfg, sizeof(wifi_cfg));
    }
    prefs.getString("host", host, sizeof(host));
    if(!*host)
        strcpy(host, WIFI_HOST_DEFAULT);

    setenv("TZ", TIME_TZ, 1);       // local time also before the first sync
    tzset();

    // why a connection attempt fails, 8 = we disconnected ourselves
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        if(info.wifi_sta_disconnected.reason != 8)
            fail_reason = info.wifi_sta_disconnected.reason;
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

    start();
}

void wifi_boot_done (void)
{
    boot_end = millis();
}

void wifi_apply (void)
{
    prefs.putBytes("cfg", &wifi_cfg, sizeof(wifi_cfg));
    start();
}

void wifi_poll (void)
{
    if(scan_print && scanning)
        wifi_scan_result();     // console "scan", also with WiFi off

    if(state == Wifi_Off || scanning || scan_paused)
        return;

    if(begin_pending) {
        if(millis() - begin_at >= WIFI_SETTLE_MS && boot_end && (int32_t)(millis() - boot_end - WIFI_BOOT_MS) >= 0)
            begin_now();
        return;
    }
    if(state == Wifi_Connecting && millis() - connecting_since >= WIFI_RETRY_MS) {
        Serial.printf("WiFi: no connection to '%s' after %u s, again\n", wifi_cfg.ssid, WIFI_RETRY_MS / 1000);
        WiFi.disconnect();
        begin_pending = true;
        begin_at = millis();
        return;
    }

    static uint8_t reported = 0;
    if(fail_reason != reported) {
        reported = fail_reason;
        if(reported && state != Wifi_Connected)
            Serial.printf("WiFi: no connection to '%s': %s (%u)\n", wifi_cfg.ssid, wifi_fail_text(), reported);
    }

    // the first login after a start is refused with 202 (auth fail) nearly every time, the next one works
    if(state == Wifi_Connecting && fail_reason == 202 && fast_tries < 2) {
        fast_tries++;
        fail_reason = 0;
        WiFi.disconnect();
        begin_pending = true;
        begin_at = millis();
        return;
    }

    if(WiFi.status() == WL_CONNECTED) {
        if(state != Wifi_Connected) {
            state = Wifi_Connected;
            fast_tries = 0;
            fail_reason = 0;
            strlcpy(ip, WiFi.localIP().toString().c_str(), sizeof(ip));
            Serial.printf("WiFi: connected to '%s', IP %s\n", wifi_cfg.ssid, ip);
            time_next = millis();
        }
        if((int32_t)(millis() - time_next) >= 0) {
            configTzTime(TIME_TZ, "pool.ntp.org", "time.google.com");
            time_next = millis() + TIME_RESYNC_MS;
        }
    } else if(state == Wifi_Connected) {
        state = Wifi_Connecting;    // reconnects by itself, else again after WIFI_RETRY_MS
        connecting_since = millis();
    }
}

// after a scan: WiFi off again, or the paused connection attempt goes on
static void scan_done (void)
{
    if(state == Wifi_Off)
        WiFi.mode(WIFI_OFF);
    else if(scan_paused) {
        scan_paused = false;
        begin_pending = true;
        begin_at = millis();
    }
}

void wifi_scan_start (void)
{
    if(scanning)
        return;

    board_init_once();
    if(WiFi.getMode() == WIFI_OFF)
        WiFi.mode(WIFI_STA);    // scanning needs the station mode

    // the WiFi chip refuses to scan while it tries to connect: the attempt waits for the scan
    if(state == Wifi_Connecting && !scan_paused) {
        WiFi.setAutoReconnect(false);
        WiFi.disconnect();
        scan_paused = true;
        delay(100);
    }

    WiFi.scanDelete();
    scanning = WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING;
    if(!scanning) {
        delay(200);
        scanning = WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING;
    }
    scan_failed = !scanning;
    scan_n = 0;
    if(scan_failed)
        scan_done();
}

int wifi_scan_result (void)
{
    if(!scanning)
        return scan_failed ? WIFI_SCAN_ERROR : scan_n;

    int n = WiFi.scanComplete();
    if(n == WIFI_SCAN_RUNNING)
        return -1;

    scanning = false;
    scan_failed = n < 0;
    scan_n = 0;

    if(scan_print) {
        if(n > 0) {
            Serial.printf("WiFi scan: %d networks\n", n);
            for(int i = 0; i < n; i++) {
                String ssid = WiFi.SSID(i);
                Serial.printf("  ch %2d  %4d dBm  %s\n", (int)WiFi.channel(i), (int)WiFi.RSSI(i),
                              ssid.length() ? ssid.c_str() : "(hidden)");
            }
        } else
            Serial.println("WiFi scan: nothing found");
        scan_print = false;
    }

    // sorted by signal strength, the same network may show up more than once
    for(int i = 0; i < n && scan_n < WIFI_SCAN_MAX; i++) {
        String ssid = WiFi.SSID(i);
        bool dup = ssid.length() == 0;
        for(int j = 0; j < scan_n && !dup; j++)
            dup = ssid == scan_ssid[j];
        if(!dup)
            strlcpy(scan_ssid[scan_n++], ssid.c_str(), sizeof(scan_ssid[0]));
    }
    WiFi.scanDelete();
    scan_done();

    return scan_failed ? WIFI_SCAN_ERROR : scan_n;
}

void wifi_scan_console (void)
{
    scan_print = true;
    wifi_scan_start();
    if(scan_failed) {
        scan_print = false;
        Serial.println("WiFi scan: could not start");
    }
}

const char *wifi_scan_ssid (int i)
{
    return i >= 0 && i < scan_n ? scan_ssid[i] : "";
}

const char *wifi_fail_text (void)
{
    static char buf[24];

    switch(fail_reason) {
        case 0:
            return "";
        case 201: case 210: case 211: case 212:
            return "network not found";
        case 2: case 15: case 202: case 204: case 205:
            return "wrong password?";
        case 200:
            return "signal lost";
        default:
            snprintf(buf, sizeof(buf), "error %u", fail_reason);
            return buf;
    }
}

const char *wifi_host (void)
{
    return host;
}

void wifi_set_host (const char *name)
{
    char h[33];
    size_t n = 0;

    for(; *name && n < sizeof(h) - 1; name++) {
        char c = *name >= 'A' && *name <= 'Z' ? *name + 32 : *name;
        if((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c == '-' && n))
            h[n++] = c;
    }
    h[n] = '\0';
    strcpy(host, n ? h : WIFI_HOST_DEFAULT);
    prefs.putString("host", host);
}

wifi_state_t wifi_state (void)
{
    return state;
}

wifi_state_t wifi_home_state (void)
{
    return state;
}

const char *wifi_ip (void)
{
    return state == Wifi_Connected ? ip : "";
}

int wifi_rssi (void)
{
    return state == Wifi_Connected ? WiFi.RSSI() : 0;
}

bool wifi_time_valid (void)
{
    return time(NULL) > 1700000000;     // after 2023: set
}
