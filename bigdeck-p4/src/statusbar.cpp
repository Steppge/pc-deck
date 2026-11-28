// Status bar, see statusbar.h. Every label is only set when its text changes: LVGL redraws a label on every
// lv_label_set_text, and needless redraws cost PSRAM bandwidth the video output needs (underruns).

#include <Arduino.h>
#include "config.h"
#include "statusbar.h"
#include "deck.h"
#include "wlan.h"
#include "battery.h"
#include "beep.h"
#include "appslot.h"

#define COL_BAR     0x0B0C10
#define COL_TEXT    0xEBEBF0
#define COL_DIM     0x82879A
#define COL_OK      0x2CF086
#define COL_WARN    0xF0BE3C
#define COL_RED     0xEB5050
#define COL_LINE    0x262A33
#define COL_CNC     0xF0A030

#define CNC_W       120
#define CNC_HOLD_MS 1500

static lv_obj_t *conn_lbl, *wifi_lbl, *batt_lbl, *clock_lbl;
static lv_obj_t *cnc_btn, *cnc_fill, *cnc_lbl;
static lv_timer_t *cnc_timer;
static uint32_t cnc_since = 0;
static bool cnc_held = false, cnc_done = false;

static lv_obj_t *label (lv_obj_t *parent, const lv_font_t *font, uint32_t col)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_label_set_text(l, "");
    return l;
}

// text and colour, only when changed
static void set (lv_obj_t *l, const char *txt, uint32_t col, String &shown, uint32_t &shown_col)
{
    if(shown != txt) {
        shown = txt;
        lv_label_set_text(l, txt);
    }
    if(shown_col != col) {
        shown_col = col;
        lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    }
}

// CNC key: while held its colour rises from below, after CNC_HOLD_MS the other app slot starts
static void cnc_tick (lv_timer_t *t)
{
    if(!cnc_held) {
        lv_obj_add_flag(cnc_fill, LV_OBJ_FLAG_HIDDEN);
        lv_timer_pause(cnc_timer);
        return;
    }
    uint32_t held = millis() - cnc_since;
    int h = lv_obj_get_height(cnc_btn) * (int)min(held, (uint32_t)CNC_HOLD_MS) / CNC_HOLD_MS;
    lv_obj_set_height(cnc_fill, h);
    lv_obj_align(cnc_fill, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_update_flag(cnc_fill, LV_OBJ_FLAG_HIDDEN, h <= 0);
    if(held >= CNC_HOLD_MS && !cnc_done) {
        cnc_done = true;
        lv_label_set_text(cnc_lbl, "...");
        lv_refr_now(NULL);
        if(!app_switch(false)) {        // restarts when it works
            beep(2, 80, 80);
            lv_label_set_text(cnc_lbl, "keine\nCNC");
        }
    }
}

static void cnc_event (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_PRESSED) {
        cnc_held = true;
        cnc_done = false;
        cnc_since = millis();
        lv_timer_resume(cnc_timer);
    } else if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        cnc_held = false;
        lv_label_set_text(cnc_lbl, "CNC");
    }
}

void statusbar_create (lv_obj_t *root)
{
    lv_obj_t *bar = lv_obj_create(root);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, LV_PCT(100), STATUS_H);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_BAR), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(COL_LINE), 0);

    lv_obj_t *name = label(bar, &lv_font_montserrat_24, COL_TEXT);
    lv_label_set_text(name, "Big-Deck");
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 20, 0);
    conn_lbl = label(bar, &lv_font_montserrat_20, COL_DIM);
    lv_obj_align(conn_lbl, LV_ALIGN_LEFT_MID, 160, 1);

    // CNC key at the right edge
    cnc_btn = lv_obj_create(bar);
    lv_obj_remove_style_all(cnc_btn);
    lv_obj_set_size(cnc_btn, CNC_W - 16, STATUS_H - 12);
    lv_obj_align(cnc_btn, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_remove_flag(cnc_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cnc_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(cnc_btn, lv_color_hex(0x2C303A), 0);
    lv_obj_set_style_bg_opa(cnc_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cnc_btn, 10, 0);
    lv_obj_set_style_border_width(cnc_btn, 2, 0);
    lv_obj_set_style_border_color(cnc_btn, lv_color_hex(COL_CNC), 0);
    lv_obj_set_style_border_opa(cnc_btn, 150, 0);
    lv_obj_set_style_clip_corner(cnc_btn, true, 0);
    lv_obj_add_event_cb(cnc_btn, cnc_event, LV_EVENT_ALL, NULL);
    cnc_fill = lv_obj_create(cnc_btn);
    lv_obj_remove_style_all(cnc_fill);
    lv_obj_set_width(cnc_fill, LV_PCT(100));
    lv_obj_set_style_bg_color(cnc_fill, lv_color_hex(COL_CNC), 0);
    lv_obj_set_style_bg_opa(cnc_fill, 150, 0);
    lv_obj_remove_flag(cnc_fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(cnc_fill, LV_OBJ_FLAG_HIDDEN);
    cnc_lbl = label(cnc_btn, &lv_font_montserrat_20, COL_TEXT);
    lv_obj_set_style_text_align(cnc_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(cnc_lbl, "CNC");
    lv_obj_center(cnc_lbl);
    cnc_timer = lv_timer_create(cnc_tick, 30, NULL);
    lv_timer_pause(cnc_timer);

    clock_lbl = label(bar, &lv_font_montserrat_32, COL_TEXT);
    lv_obj_align(clock_lbl, LV_ALIGN_RIGHT_MID, -20 - CNC_W, 0);
    batt_lbl = label(bar, &lv_font_montserrat_20, COL_DIM);
    lv_obj_align(batt_lbl, LV_ALIGN_RIGHT_MID, -140 - CNC_W, 1);
    wifi_lbl = label(bar, &lv_font_montserrat_20, COL_DIM);
    lv_obj_align(wifi_lbl, LV_ALIGN_RIGHT_MID, -290 - CNC_W, 1);
}

void statusbar_update (void)
{
    static uint32_t last = 0;
    static String s_conn, s_wifi, s_batt, s_clock;
    static uint32_t c_conn = 0, c_wifi = 0, c_batt = 0, c_clock = 0;
    if(!conn_lbl || (last && millis() - last < 1000))
        return;
    last = millis() | 1;
    char buf[64];

    deck_link_t c = deck_link();
    set(conn_lbl, c == Link_Usb ? LV_SYMBOL_USB "  App per USB" : c == Link_Wifi ? LV_SYMBOL_WIFI "  App per WLAN"
                  : "keine Verbindung zur App", c == Link_None ? COL_DIM : COL_OK, s_conn, c_conn);

    wifi_state_t w = wifi_state();
    if(w == Wifi_Connected) {
        int r = wifi_rssi();
        snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI "  %s", wifi_cfg.ssid);
        set(wifi_lbl, buf, r > -67 ? COL_TEXT : r > -78 ? COL_WARN : COL_RED, s_wifi, c_wifi);
    } else if(w == Wifi_Connecting)
        set(wifi_lbl, LV_SYMBOL_WIFI "  ...", COL_WARN, s_wifi, c_wifi);
    else
        set(wifi_lbl, "", COL_DIM, s_wifi, c_wifi);
    static int wifi_x = -290 - CNC_W;
    int want_x = (battery_present() ? -290 : -140) - CNC_W;    // without a battery the WiFi moves next to the clock
    if(want_x != wifi_x) {
        wifi_x = want_x;
        lv_obj_align(wifi_lbl, LV_ALIGN_RIGHT_MID, wifi_x, 1);
    }

    if(battery_present()) {
        int p = battery_percent();
        const char *sym = p >= 90 ? LV_SYMBOL_BATTERY_FULL : p >= 60 ? LV_SYMBOL_BATTERY_3 : p >= 35 ? LV_SYMBOL_BATTERY_2
                        : p >= 10 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
        snprintf(buf, sizeof(buf), "%s%s %d%%", battery_charging() ? LV_SYMBOL_CHARGE " " : "", sym, p);
        set(batt_lbl, buf, battery_volts() >= BATT_GREEN_V ? COL_OK : p < 15 ? COL_RED : COL_DIM, s_batt, c_batt);
    } else
        set(batt_lbl, "", COL_DIM, s_batt, c_batt);

    if(wifi_time_valid()) {
        time_t now = time(NULL);
        struct tm t;
        localtime_r(&now, &t);
        snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
        set(clock_lbl, buf, COL_TEXT, s_clock, c_clock);
    } else
        set(clock_lbl, "--:--", COL_DIM, s_clock, c_clock);
}
