#pragma once

#include <Arduino.h>

// Home network of the Big-Deck: set by the PC-Deck app (WIFI SET over USB) or the console, the clock over NTP.
// The WiFi comes from the ESP32-C6 co-processor (ESP-Hosted over SDIO, wifi_board_init() in the shared
// wifi_c6.cpp). Same names as wlan.h of the display project, without machine network, OTA and web interface.
//
// Stored in the NVS namespace "bdwifi" of this firmware. At the very first start it takes the home network of
// the CNC firmware (namespace "wifi", only read).

#define WIFI_HOST_DEFAULT "bigdeck"

enum wifi_state_t { Wifi_Off, Wifi_Connecting, Wifi_Connected };

struct wifi_cfg_t {         // same layout as in the CNC firmware
    bool enabled;
    char ssid[33];
    char pass[65];
    char ota[33];           // unused here
};

extern wifi_cfg_t wifi_cfg;

void wifi_begin (void);
void wifi_board_init (void);                // ESP32-C6 reset and SDIO pins (wifi_c6.cpp of the display project)
void wifi_boot_done (void);                 // end of setup(): the first connection comes a second later
void wifi_poll (void);                      // from loop(): connection, NTP, scan
void wifi_apply (void);                     // store wifi_cfg and (re)start or stop WiFi
wifi_state_t wifi_state (void);
wifi_state_t wifi_home_state (void);        // the same (no machine network here)
const char *wifi_ip (void);
int wifi_rssi (void);                       // dBm, 0 = not connected
const char *wifi_host (void);
void wifi_set_host (const char *name);      // stored, only a-z, 0-9 and - are kept, applied by wifi_apply()
bool wifi_time_valid (void);                // localtime() is set

#define WIFI_SCAN_MAX   16
#define WIFI_SCAN_ERROR -2

void wifi_scan_start (void);                // pauses a connection attempt meanwhile
int wifi_scan_result (void);                // -1 while scanning, WIFI_SCAN_ERROR, else the number of networks found
const char *wifi_scan_ssid (int i);         // sorted by signal strength, no duplicates
void wifi_scan_console (void);              // console "scan": every network with channel and signal
const char *wifi_fail_text (void);          // why the connection attempt fails, "" = no reason known
