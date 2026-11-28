// Big-Deck firmware: the Elecrow CrowPanel Advanced 9" ESP32-P4 (board V1.2, 1024x600) as a deck of the PC-Deck
// app, in the app slot app1 next to the CNC firmware (app0). Same protocol as the Big-Deck mode of the display
// firmware (deck.cpp, protocol 43): tiles, live tiles, pages, designs, dimming with the clock, PC buttons,
// volume, rotary encoder, WiFi with pairing.
//
// Console on the USB-C "UART" (CH340, 921600 baud; lower case lines, the app sends upper case ones):
//   status, app, app switch [force], ssid <network>, pass <password>, wifi on|off, name <name>, scan,
//   batt [volts], battlog on|off|dump, shot, resync, trace, restart

#include <Arduino.h>
#include <lvgl.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include "config.h"
#include "display.h"
#include "touch.h"
#include "beep.h"
#include "battery.h"
#include "wlan.h"
#include "deck.h"
#include "statusbar.h"
#include "appslot.h"

static uint32_t tick (void)
{
    return millis();
}

// "shot": the screen as raw RGB565 (little endian) for tools/shot.py of the display project:
// "SHOT <w> <h> <bytes>\n", the pixels, "\nSHOTEND\n"
static void shot (void)
{
    lv_obj_t *scr = lv_screen_active();
    int32_t w = lv_obj_get_width(scr), h = lv_obj_get_height(scr);
    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    uint32_t size = stride * h;
    uint8_t *mem = (uint8_t *)heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM);
    lv_draw_buf_t db;

    if(!mem) {
        Serial.println("shot: no memory");
        return;
    }
    lv_draw_buf_init(&db, w, h, LV_COLOR_FORMAT_RGB565, stride, mem, size);
    if(lv_snapshot_take_to_draw_buf(scr, LV_COLOR_FORMAT_RGB565, &db) != LV_RESULT_OK)
        Serial.println("shot: failed");
    else {
        Serial.printf("SHOT %ld %ld %lu\n", (long)w, (long)h, (unsigned long)size);
        for(uint32_t i = 0; i < size; i += 4096) {
            Serial.write(mem + i, min((uint32_t)4096, size - i));
            delay(1);
        }
        Serial.flush();
        Serial.print("\nSHOTEND\n");
    }
    heap_caps_free(mem);
}

static void status (void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    Serial.printf("%s %s (%s), built %s %s, up %lu s\n", FW_NAME, FW_VERSION, run ? run->label : "?", __DATE__, __TIME__,
                  (unsigned long)(millis() / 1000));
    // passwords are not echoed
    Serial.printf("WiFi %s, network '%s', password %s, state %d %s, IP %s, name %s, %d dBm\n",
                  wifi_cfg.enabled ? "on" : "off", wifi_cfg.ssid, *wifi_cfg.pass ? "set" : "empty", (int)wifi_state(),
                  wifi_fail_text(), wifi_ip(), wifi_host(), wifi_rssi());
    deck_report();
    if(battery_present())
        battery_console("");
    Serial.printf("CPU %u MHz\n", (unsigned)getCpuFrequencyMhz());
    Serial.printf("memory free at least: internal %u (largest block %u), PSRAM %u bytes; loop stack free at least %u bytes\n",
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if(WiFi.getMode() != WIFI_OFF)
        Serial.printf("WiFi transmit power %.2f dBm\n", (int)WiFi.getTxPower() / 4.0f);
    display_report();
}

static void console (char *line)
{
    char *arg = strchr(line, ' ');
    if(arg)
        *arg++ = '\0';
    else
        arg = (char *)"";

    if(!strcmp(line, "status"))
        status();
    else if(!strcmp(line, "app"))
        app_console(arg);
    else if(!strcmp(line, "ssid") || !strcmp(line, "pass") || !strcmp(line, "wifi")) {
        if(!strcmp(line, "ssid"))
            strlcpy(wifi_cfg.ssid, arg, sizeof(wifi_cfg.ssid));
        else if(!strcmp(line, "pass"))
            strlcpy(wifi_cfg.pass, arg, sizeof(wifi_cfg.pass));
        else
            wifi_cfg.enabled = !strcmp(arg, "on");
        wifi_apply();
        Serial.printf("WiFi %s, network '%s', password %s\n", wifi_cfg.enabled ? "on" : "off", wifi_cfg.ssid,
                      *wifi_cfg.pass ? "set" : "empty");
    } else if(!strcmp(line, "name")) {
        wifi_set_host(arg);
        wifi_apply();
        Serial.printf("name %s\n", wifi_host());
    } else if(!strcmp(line, "scan"))
        wifi_scan_console();
    else if(!strcmp(line, "batt"))
        battery_console(arg);
    else if(!strcmp(line, "battlog"))
        battlog_console(arg);
    else if(!strcmp(line, "shot"))
        shot();
    else if(!strcmp(line, "trace"))
        trace_report();
    else if(!strcmp(line, "resync")) {
        uint32_t t = millis();
        bool ok = display_resync();
        Serial.printf("resync %s, %lu ms\n", ok ? "done" : "failed", (unsigned long)(millis() - t));
    } else if(!strcmp(line, "restart")) {
        Serial.println("restart");
        Serial.flush();
        esp_restart();
    } else
        Serial.println("commands: status, app, app switch [force], ssid <network>, pass <password>, wifi on|off, "
                       "name <name>, scan, batt [volts], battlog on|off|dump, shot, resync, trace, restart");
}

void setup (void)
{
    Serial.setRxBufferSize(16384);  // a whole icon (8 KB) and the commands around it
    Serial.begin(CONSOLE_BAUD);
    // the receive interrupt by default only comes at 120 of the 128 FIFO bytes: 8 bytes = 87 us at 921600 baud,
    // too little room against other interrupts, blocks of 4 KB lost bytes. 32 leaves 1 ms.
    Serial.setRxFIFOFull(32);
    delay(200);
    Serial.printf("\n%s %s, built %s %s, chip rev %d, %u MHz, PSRAM %u bytes\n", FW_NAME, FW_VERSION, __DATE__, __TIME__,
                  ESP.getChipRevision(), ESP.getCpuFreqMHz(), ESP.getPsramSize());
    display_boot_info();
    app_console("");

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *disp = display_begin();
    Serial.println(disp ? "display ok" : "display FAILED");
    if(disp && touch_begin()) {
        touch_indev(disp);
        Serial.println("touch ok");
    }

    beep_begin();
    battery_begin();
    wifi_begin();                   // before the user interface: the link to the WiFi chip needs internal DMA memory
    deck_begin(console);

    if(disp) {
        lv_obj_t *scr = lv_screen_active();
        lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(scr, lv_color_hex(0x121216), 0);
        statusbar_create(scr);
        deck_ui(scr, STATUS_H);     // also sets the backlight
    }
    Serial.printf("free internal RAM %u bytes, PSRAM %u bytes\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    wifi_boot_done();               // the WiFi connects a second after the rest is up
}

void loop (void)
{
    trace_beat(0);
    trace_step(0, 2);
    deck_poll();                    // also reads the console
    trace_step(0, 3);
    display_poll();                 // video output: resync after an underrun
    trace_step(0, 4);
    battery_poll();
    trace_step(0, 5);
    wifi_poll();
    trace_step(0, 8);
    statusbar_update();
    trace_step(0, 9);
    lv_timer_handler();
    trace_step(0, 10);
    beep_poll();
    delay(2);
}
