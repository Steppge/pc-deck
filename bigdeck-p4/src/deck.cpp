// Big-Deck: the display works as a deck of the PC-Deck app, with the protocol of the deck firmware
// (F:\VisualCode\PC-Deck\pcdeck\firmware). Split off the display firmware (grblHAL-Plugin-Display deck.cpp,
// commit 2d18068, protocol 43) for the stand-alone Big-Deck firmware in app1, without the CNC parts. The app sends the layout (pages, tiles, 64x64 icons),
// the deck shows it and reports taps, page changes and the encoder.
//
// Channels: the console UART (USB-C "UART", CH340, 921600 baud) and TCP in the home network after the
// mutual HMAC login with the key from the pairing over USB. Answers go to the channel of the last line.
//
// Big-Deck only (1024x600): three PC buttons at the right edge (FW 43, before a volume slider), each
// sent after holding it SYS_HOLD_MS, no answer (the app shows a 10 s countdown on its OSD, any input aborts it):
//   Deck -> PC: SYS SLEEP | SYS RESTART | SYS OFF      (energy saving, restart, shut down without saving)
//   PC -> Deck: VOL <0..100> shown in the square below the buttons (the volume itself is set with the knob),
//               MUTE 1|0 the mute state (red mute symbol and frame, the value grey)
//
// Since FW 38: designs (THEME, page image IMG page 470x270 RGB565 little endian, shown 2x over the tile area),
// dimming with a big clock (OPT, TIME) and the build effect. The boot image (IMG boot) is taken and thrown
// away, the block world of Deck 1/2 is not drawn. Not: firmware updates through the app (FWINFO: no space).

#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <vector>
#include "mbedtls/md.h"
#include "src/widgets/slider/lv_slider_private.h"     // knob area for the fader grooves
#include "pins.h"
#include "wlan.h"
#include "display.h"
#include "deck.h"
#include "battery.h"
#include "beep.h"

LV_FONT_DECLARE(font_clock_120)

#define DECK_FW         "43"      // 41: TAPXY (PRESS with the tap position), 42: corner buttons (icon bit 1), 43: SYS buttons
#define DECK_W          1024
#define DECK_H          600
#define NET_PORT        5555
#define DISC_PORT       5556
#define PC_TIMEOUT_MS   5000    // no line from the app for this long: not connected (USB)
#define NET_TIMEOUT_MS 12000    // the same over WiFi
#define USB_DATA_MS     3000    // the app sends a PING every second over USB
#define LONG_MS          600    // long tap: yellow frame, LONG on release
#define DELETE_MS       1500    // red frame and the question "Delete tile?"
#define KNOB_LONG_MS    1500
#define ENC_SEND_MS       25
#define OSD_MS          1200

#define ICON_SZ         64
#define ICON_BYTES      (ICON_SZ * ICON_SZ * 2)
#define MAX_PAGES       8
#define MAX_COLS        6
#define MAX_ROWS        4
#define MAX_TILES       (MAX_COLS * MAX_ROWS)
#define NAV_H           56
#define GAP             10
#define VOL_W           84      // PC buttons at the right edge (the volume slider until FW 42)
#define GRID_W          (DECK_W - VOL_W)
#define SYS_N           3
#define SYS_HOLD_MS     1000    // a PC button sends after being held this long
#define SYS_GAP         14

#define COL_BG      0x121216
#define COL_TILE    0x2C303A
#define COL_TEXT    0xEBEBF0
#define COL_DIM     0x82879A
#define COL_ACCENT  0x5096FF
#define COL_LONG    0xEB5050
#define COL_WARN    0xF0BE3C
#define COL_FULL    0x2CF086    // battery really full (the green of the CNC theme)

#define LAYOUT_FILE "/deck_layout.txt"
#define THEME_FILE  "/theme.txt"
#define PAGE_FILE   "/page.bin"
#define PAGE_W      470         // page image: half the tile area (940x540), shown 2x
#define PAGE_H      270
#define PAGE_BYTES  (PAGE_W * PAGE_H * 2)
#define KEY565      0x2987      // RGB(44,48,58): the app draws the icons on this colour, see-through on a design
#define TILE_BYTES  (ICON_BYTES + ICON_SZ * ICON_SZ)    // RGB565 + alpha plane

struct theme_t {
    bool on = false;
    String hash = "none";
    uint16_t tile_top = 0, tile_bot = 0, border_top = 0, border_bot = 0;     // RGB565
    uint8_t style = 3;          // 0 flat, 1 vertical, 2 diagonal (drawn vertical), 3 glass
    uint8_t alpha = 204;        // opacity of the tiles
};

struct tile_t {
    uint8_t page, idx;
    bool icon;
    bool corners;       // sound tile: buttons in the upper corners (TILE/TSET icon field bit 1, FW 42)
    String label;
};

struct live_t {
    bool used, icon;
    String label;
    uint8_t *buf;       // icon as received (raw or packed)
    int len, cap;
};

static void (*console_cb)(char *line) = NULL;
static String deck_id, net_key;
static Preferences prefs;
static const bool mode_on = true;     // always the deck here (the display firmware also had the CNC screen)

// layout
static std::vector<tile_t> tiles, pending;
static int g_cols = 0, g_rows = 0, g_pages = 0, cur_page = 0;
static String g_hash = "none";
static int p_cols, p_rows, p_pages;
static String p_hash;
static String page_title[MAX_PAGES];
static live_t live[MAX_TILES];

// channel
static Print *io = &Serial;
static Stream *in = &Serial;
static bool from_net = false, via_net = false;
static uint32_t last_pc = 0, last_serial = 0;
static bool pc_seen = false;

// network
static WiFiServer net_server(NET_PORT);
static WiFiClient net_client;
static WiFiUDP disc;
static bool net_started = false, net_auth = false;
static String net_nonce;
static uint32_t net_last = 0;

// buffers
static uint16_t *icon_buf;              // one unpacked icon
static uint8_t *z_buf;                  // packed data while receiving
static uint8_t *blk;                    // 4 KB blocks (images, refused)

// user interface
static lv_obj_t *page_obj, *grid, *nav, *nav_title, *wait_box, *wait_lbl, *ask_box, *osd_box, *osd_lbl, *osd_bar;
static lv_obj_t *tile_obj[MAX_TILES], *tile_img[MAX_TILES], *tile_lbl[MAX_TILES];
static lv_obj_t *tile_cl[MAX_TILES], *tile_cr[MAX_TILES];     // corner buttons of sound tiles
static lv_image_dsc_t corner_dsc[2];                            // left "from the start", right "0.5 s back"
static int corner_d = 0;
static lv_image_dsc_t tile_dsc[MAX_TILES];
static int area_y, area_h;
static int down_tile = -1, ask_tile = -1;
static uint32_t down_since = 0;
static bool long_sent = false, delete_armed = false;
static bool tap_xy = false;     // TAPXY 1 from the app: PRESS with the tap position, until the next HELLO
static bool dragging = false;           // long held stored tile is dragged to another place (MOVE, FW 40)
static int drag_target = -1;            // place under the finger, framed also when empty
static lv_point_t down_pt;
static lv_obj_t *drag_box;              // accent frame on the target place
static uint32_t osd_until = 0;
static lv_obj_t *vol_box;                                       // the column of the PC buttons
static lv_obj_t *sys_btn[SYS_N], *sys_fill[SYS_N];
static lv_obj_t *vol_sq, *vol_sym, *vol_val;                    // volume of the PC, square at the bottom
static int vol_now = -1;
static bool vol_muted = false;
#define COL_VOL     0x2CF086    // frame of the volume square, red while muted

static void vol_show (void)
{
    if(!vol_val)
        return;
    bool mute = vol_muted || vol_now == 0;
    if(vol_now >= 0)
        lv_label_set_text_fmt(vol_val, "%d", vol_now);
    lv_label_set_text(vol_sym, mute ? LV_SYMBOL_MUTE : vol_now <= 50 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(vol_sym, lv_color_hex(mute ? COL_LONG : COL_DIM), 0);
    lv_obj_set_style_text_color(vol_val, lv_color_hex(vol_muted ? COL_DIM : COL_TEXT), 0);
    lv_obj_set_style_border_color(vol_sq, lv_color_hex(mute ? COL_LONG : COL_VOL), 0);
}
static lv_timer_t *sys_timer;
static int sys_held = -1;                                       // button held now
static uint32_t sys_since = 0;
static bool sys_sent = false;
static const char *const sys_cmd[SYS_N] = { "SLEEP", "RESTART", "OFF" };
static const char *const sys_text[SYS_N] = { "Energie\nsparen", "Neu-\nstarten", "Herunter-\nfahren" };
static const uint32_t sys_col[SYS_N] = { 0x5096FF, 0xF0A030, 0xEB5050 };
static bool drawn_ok = false;

// designs
static theme_t theme;
static lv_obj_t *page_img, *tile_shine[MAX_TILES];
static lv_image_dsc_t page_dsc;
static File img_file;
static unsigned img_left = 0;
static bool img_discard = false;

// display options (OPT) and dimming
static bool opt_build = false, opt_clock = false;
static uint32_t dim_ms = 0;
static uint8_t dim_bri = 25;
static bool dimmed = false, wake_hold = false;
static uint32_t enc_active = 0;
static lv_obj_t *wake_obj, *clock_lbl, *date_lbl, *batt_lbl;
static int clock_min = -1;

// ---------------------------------------------------------------- helpers

static String from_hex (const char *h)
{
    String out;
    for(; h[0] && h[1]; h += 2) {
        char b[3] = { h[0], h[1], 0 };
        out += (char)strtol(b, NULL, 16);
    }
    return out;
}

static String to_hex (const String &s)
{
    static const char *d = "0123456789abcdef";
    String out;
    for(size_t i = 0; i < s.length(); i++) {
        out += d[(uint8_t)s[i] >> 4];
        out += d[(uint8_t)s[i] & 15];
    }
    return out;
}

static String hmac_hex (const String &key, const String &text)
{
    uint8_t out[32];
    static const char *d = "0123456789abcdef";
    String h;

    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)key.c_str(), key.length(),
                    (const uint8_t *)text.c_str(), text.length(), out);
    for(int i = 0; i < 32; i++) {
        h += d[out[i] >> 4];
        h += d[out[i] & 15];
    }
    return h;
}

static bool same_text (const String &a, const String &b)
{
    if(a.length() != b.length())
        return false;
    uint8_t diff = 0;
    for(size_t i = 0; i < a.length(); i++)
        diff |= a[i] ^ b[i];
    return diff == 0;
}

// exactly n bytes of raw data after a command line, at most ms without new data
static size_t read_exact (uint8_t *buf, size_t n, uint32_t ms = 3000)
{
    size_t got = 0;
    uint32_t t0 = millis();

    while(got < n && millis() - t0 < ms) {
        int a = in->available();
        if(a > 0) {
            got += in->readBytes(buf + got, min((size_t)a, n - got));
            t0 = millis();
        } else
            delay(1);
    }
    return got;
}

static String icon_path (int p, int i)
{
    return "/i" + String(p) + "_" + String(i) + ".bin";
}

// packed icons: control byte c; c & 0x80: (c & 0x7F) + 1 times the next pixel, else c + 1 pixels as they are
static bool unpack_icon (const uint8_t *src, size_t n, uint16_t *dst)
{
    size_t o = 0, i = 0;
    const size_t total = ICON_SZ * ICON_SZ;

    while(i < n && o < total) {
        uint8_t c = src[i++];
        size_t cnt = (c & 0x7F) + 1;
        if(o + cnt > total)
            return false;
        if(c & 0x80) {
            if(i + 2 > n)
                return false;
            uint16_t v = src[i] | (src[i + 1] << 8);
            i += 2;
            while(cnt--)
                dst[o++] = v;
        } else {
            if(i + 2 * cnt > n)
                return false;
            while(cnt--) {
                dst[o++] = src[i] | (src[i + 1] << 8);
                i += 2;
            }
        }
    }
    return o == total && i == n;
}

static bool icon_from (const uint8_t *data, size_t n, uint16_t *dst)
{
    if(n == ICON_BYTES) {
        memcpy(dst, data, ICON_BYTES);
        return true;
    }
    return n < ICON_BYTES && unpack_icon(data, n, dst);
}

static bool load_icon (int p, int i, uint16_t *dst)
{
    File f = LittleFS.open(icon_path(p, i), "r");
    if(!f)
        return false;
    size_t n = f.size();
    bool ok = n > 0 && n <= ICON_BYTES && f.read(z_buf, n) == n;
    f.close();
    return ok && icon_from(z_buf, n, dst);
}

static lv_color_t c565 (uint16_t c)
{
    return lv_color_make((c >> 11) << 3 | (c >> 13), ((c >> 5) & 0x3F) << 2 | ((c >> 9) & 3), (c & 0x1F) << 3 | ((c >> 2) & 7));
}

// alpha plane of a tile icon: the key colour is see-through (only seen on a design: plain tiles have that colour)
static void icon_alpha (uint8_t *data)
{
    const uint16_t *px = (const uint16_t *)data;
    uint8_t *a = data + ICON_BYTES;
    for(int k = 0; k < ICON_SZ * ICON_SZ; k++)
        a[k] = px[k] == KEY565 ? 0 : 255;
}

static const tile_t *find_tile (int p, int i)
{
    for(auto &t : tiles)
        if(t.page == p && t.idx == i)
            return &t;
    return NULL;
}

static void clear_live (void)
{
    for(auto &l : live)
        l.used = false;
}

static void clear_store (void)
{
    File root = LittleFS.open("/");
    std::vector<String> names;
    for(File f = root.openNextFile(); f; f = root.openNextFile()) {
        String n = f.name();
        if(n.startsWith("i") && n.endsWith(".bin"))
            names.push_back("/" + n);
        f.close();
    }
    root.close();
    for(auto &n : names)
        LittleFS.remove(n);
}

static void save_layout (void)
{
    trace("flash layout");
    File f = LittleFS.open(LAYOUT_FILE, "w");
    if(!f)
        return;
    f.printf("%d %d %d %s\n", g_cols, g_rows, g_pages, g_hash.c_str());
    for(auto &t : tiles)
        f.printf("%u %u %d %s\n", t.page, t.idx, (t.icon ? 1 : 0) | (t.corners ? 2 : 0), t.label.c_str());
    f.close();
}

static void load_layout (void)
{
    File f = LittleFS.open(LAYOUT_FILE, "r");
    if(!f)
        return;
    char hash[64] = "";
    String l = f.readStringUntil('\n');
    if(sscanf(l.c_str(), "%d %d %d %63s", &g_cols, &g_rows, &g_pages, hash) == 4) {
        g_hash = hash;
        while(f.available()) {
            l = f.readStringUntil('\n');
            int p, i, ic, off = 0;
            if(sscanf(l.c_str(), "%d %d %d %n", &p, &i, &ic, &off) >= 3) {
                tile_t t { (uint8_t)p, (uint8_t)i, (ic & 1) != 0, (ic & 2) != 0, off > 0 ? l.substring(off) : String("") };
                t.label.trim();
                tiles.push_back(t);
            }
        }
    } else
        g_cols = g_rows = g_pages = 0;
    f.close();
}

// ---------------------------------------------------------------- drawing

static bool pc_ok (void)
{
    return pc_seen && millis() - last_pc < (via_net ? NET_TIMEOUT_MS : PC_TIMEOUT_MS);
}

static int grid_h (void)
{
    return g_pages > 1 ? area_h - NAV_H : area_h;
}

static void tile_frame (int i, bool pressed, bool is_long)
{
    lv_obj_t *o = tile_obj[i];
    if(pressed) {
        lv_obj_set_style_border_width(o, 4, 0);
        lv_obj_set_style_border_color(o, lv_color_hex(delete_armed ? COL_LONG : is_long ? COL_WARN : COL_ACCENT), 0);
    } else {
        lv_obj_set_style_border_width(o, theme.on ? 2 : 0, 0);
        lv_obj_set_style_border_color(o, c565(theme.border_top), 0);
    }
}

// tiles, page bars and the page image after a THEME or IMGEND
static void apply_theme (void)
{
    if(!grid)
        return;
    bool img = theme.on && page_dsc.data;
    lv_obj_update_flag(page_img, LV_OBJ_FLAG_HIDDEN, !img);
    if(img) {
        lv_image_cache_drop(&page_dsc);
        lv_image_set_src(page_img, &page_dsc);
    }
    lv_obj_set_style_bg_opa(grid, img ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(nav, img ? LV_OPA_TRANSP : LV_OPA_COVER, 0);

    for(int i = 0; i < MAX_TILES; i++) {
        lv_obj_t *t = tile_obj[i];
        if(theme.on) {
            lv_obj_set_style_bg_color(t, c565(theme.tile_top), 0);
            lv_obj_set_style_bg_grad_color(t, c565(theme.style ? theme.tile_bot : theme.tile_top), 0);
            lv_obj_set_style_bg_grad_dir(t, theme.style ? LV_GRAD_DIR_VER : LV_GRAD_DIR_NONE, 0);
            lv_obj_set_style_bg_opa(t, img ? theme.alpha : LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(t, lv_color_hex(COL_TILE), 0);
            lv_obj_set_style_bg_grad_dir(t, LV_GRAD_DIR_NONE, 0);
            lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        }
        lv_obj_update_flag(tile_shine[i], LV_OBJ_FLAG_HIDDEN, !(theme.on && theme.style == 3));
        tile_frame(i, false, false);
    }
}

static bool parse_theme (const char *line)
{
    char hash[40] = { 0 };
    unsigned t1, t2, b1, b2, st, al;
    if(sscanf(line, "%39s %x %x %x %x %u %u", hash, &t1, &t2, &b1, &b2, &st, &al) != 7)
        return false;
    theme.hash = hash;
    theme.tile_top = t1;
    theme.tile_bot = t2;
    theme.border_top = b1;
    theme.border_bot = b2;
    theme.style = min(st, 3u);
    theme.alpha = min(al, 255u);
    theme.on = true;
    return true;
}

static void load_page_image (void)
{
    File f = LittleFS.open(PAGE_FILE, "r");
    bool ok = f && f.size() == PAGE_BYTES;
    if(ok) {
        if(!page_dsc.data)
            page_dsc.data = (const uint8_t *)ps_malloc(PAGE_BYTES);
        ok = page_dsc.data && f.read((uint8_t *)page_dsc.data, PAGE_BYTES) == PAGE_BYTES;
    }
    if(f)
        f.close();
    if(!ok && page_dsc.data) {
        free((void *)page_dsc.data);
        page_dsc.data = NULL;
    }
}

static void load_theme (void)
{
    theme = theme_t();
    File f = LittleFS.open(THEME_FILE, "r");
    if(f) {
        String line = f.readStringUntil('\n');
        f.close();
        parse_theme(line.c_str());
    }
    if(theme.on)
        load_page_image();
}

// Corner buttons as ARGB8888 images, drawn with 4x4 supersampling: left a grey disc with |<, right a blue
// disc with a circular arrow (gap at the lower left, head at 200 degrees) and << in the middle.
static bool in_tri (float x, float y, float ax, float ay, float bx, float by, float cx, float cy)
{
    float d1 = (x - bx) * (ay - by) - (ax - bx) * (y - by);
    float d2 = (x - cx) * (by - cy) - (bx - cx) * (y - cy);
    float d3 = (x - ax) * (cy - ay) - (cx - ax) * (y - ay);
    return !(((d1 < 0) || (d2 < 0) || (d3 < 0)) && ((d1 > 0) || (d2 > 0) || (d3 > 0)));
}

static bool corner_white (int which, float u, float v)     // u right, v up, unit disc
{
    if(which == 0)
        return (u >= -0.44f && u <= -0.28f && v >= -0.38f && v <= 0.38f) ||
               in_tri(u, v, -0.26f, 0.0f, 0.40f, 0.40f, 0.40f, -0.40f);

    float r = sqrtf(u * u + v * v), a = atan2f(v, u) * 180.0f / (float)M_PI;
    if(a < 0.0f)
        a += 360.0f;
    if(r >= 0.52f && r <= 0.66f && !(a > 200.0f && a < 250.0f))
        return true;
    // arrow head at the end of the arc (200 degrees), pointing along it (counterclockwise)
    float ar = 200.0f * (float)M_PI / 180.0f, px = 0.59f * cosf(ar), py = 0.59f * sinf(ar);
    float tx = -sinf(ar), ty = cosf(ar), nx = cosf(ar), ny = sinf(ar);
    if(in_tri(u, v, px - tx * 0.26f, py - ty * 0.26f, px + nx * 0.22f, py + ny * 0.22f, px - nx * 0.22f, py - ny * 0.22f))
        return true;
    return in_tri(u, v, -0.34f, 0.0f, -0.04f, 0.22f, -0.04f, -0.22f) ||
           in_tri(u, v, -0.04f, 0.0f, 0.26f, 0.22f, 0.26f, -0.22f);
}

static void corner_images (int d)
{
    if(d == corner_d || d < 8)
        return;
    corner_d = d;
    static const uint32_t disc[2] = { 0x606878, 0x308CFF };
    for(int k = 0; k < 2; k++) {
        if(corner_dsc[k].data)
            free((void *)corner_dsc[k].data);
        uint8_t *buf = (uint8_t *)ps_calloc(1, d * d * 4);
        corner_dsc[k].header.magic = LV_IMAGE_HEADER_MAGIC;
        corner_dsc[k].header.cf = LV_COLOR_FORMAT_ARGB8888;
        corner_dsc[k].header.w = d;
        corner_dsc[k].header.h = d;
        corner_dsc[k].header.stride = d * 4;
        corner_dsc[k].data_size = d * d * 4;
        corner_dsc[k].data = buf;
        if(!buf)
            continue;
        for(int y = 0; y < d; y++)
            for(int x = 0; x < d; x++) {
                int in = 0, wh = 0;
                for(int sy = 0; sy < 4; sy++)
                    for(int sx = 0; sx < 4; sx++) {
                        float u = ((x + (sx + 0.5f) / 4.0f) / d) * 2.0f - 1.0f, v = 1.0f - ((y + (sy + 0.5f) / 4.0f) / d) * 2.0f;
                        if(u * u + v * v <= 1.0f) {
                            in++;
                            if(corner_white(k, u, v))
                                wh++;
                        }
                    }
                float w = in ? (float)wh / in : 0.0f;
                uint8_t *px = buf + (y * d + x) * 4;      // B G R A
                px[0] = (uint8_t)((disc[k] & 0xFF) * (1.0f - w) + 255 * w);
                px[1] = (uint8_t)(((disc[k] >> 8) & 0xFF) * (1.0f - w) + 255 * w);
                px[2] = (uint8_t)(((disc[k] >> 16) & 0xFF) * (1.0f - w) + 255 * w);
                px[3] = (uint8_t)(in * 255 / 16);
            }
        lv_image_cache_drop(&corner_dsc[k]);
    }
}

static void draw_tile (int i)
{
    if(i < 0 || i >= MAX_TILES || !tile_obj[i])
        return;

    const tile_t *t = find_tile(cur_page, i);
    live_t &l = live[i];
    bool used = l.used || t;
    bool icon = false;
    const char *text = "";

    if(l.used) {
        text = l.label.c_str();
        icon = l.icon && l.buf && icon_from(l.buf, l.len, (uint16_t *)tile_dsc[i].data);
        if(icon)
            icon_alpha((uint8_t *)tile_dsc[i].data);
    } else if(t) {
        text = t->label.c_str();
        icon = t->icon && load_icon(cur_page, i, (uint16_t *)tile_dsc[i].data);
        if(icon)
            icon_alpha((uint8_t *)tile_dsc[i].data);
    }

    if(!used) {
        lv_obj_add_flag(tile_obj[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(tile_obj[i], LV_OBJ_FLAG_HIDDEN);

    if(icon) {
        lv_image_cache_drop(&tile_dsc[i]);
        lv_image_set_src(tile_img[i], &tile_dsc[i]);
        lv_obj_remove_flag(tile_img[i], LV_OBJ_FLAG_HIDDEN);
    } else
        lv_obj_add_flag(tile_img[i], LV_OBJ_FLAG_HIDDEN);

    // corner buttons of sound tiles, also while the tile runs as a live tile
    bool corners = t && t->corners && corner_dsc[0].data && corner_dsc[1].data;
    if(corners) {
        lv_image_set_src(tile_cl[i], &corner_dsc[0]);
        lv_image_set_src(tile_cr[i], &corner_dsc[1]);
        lv_obj_remove_flag(tile_cl[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(tile_cr[i], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(tile_cl[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(tile_cr[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_label_set_text(tile_lbl[i], text);
    lv_obj_align(tile_lbl[i], icon ? LV_ALIGN_BOTTOM_MID : LV_ALIGN_CENTER, 0, icon ? -6 : 0);
    lv_obj_set_style_text_font(tile_lbl[i], icon ? &lv_font_montserrat_18 : &lv_font_montserrat_24, 0);
    tile_frame(i, i == down_tile, long_sent);
    lv_obj_invalidate(tile_obj[i]);
}

static void place_tiles (void)
{
    int cols = max(g_cols, 1), rows = max(g_rows, 1);
    int gh = grid_h();
    int tw = (GRID_W - GAP * (cols + 1)) / cols, th = (gh - GAP * (rows + 1)) / rows;
    int label_h = 30;
    int isz = min(tw - 16, th - label_h - 12);
    int scale = isz >= ICON_SZ * 2 ? 512 : isz >= ICON_SZ * 3 / 2 ? 384 : 256;     // whole steps stay sharp

    lv_obj_set_size(grid, GRID_W, gh);
    corner_images(min(tw * 28 / 100, 64));
    for(int i = 0; i < MAX_TILES; i++) {
        int c = i % cols, r = i / cols;
        if(i >= cols * rows) {
            lv_obj_add_flag(tile_obj[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_set_pos(tile_obj[i], GAP + c * (tw + GAP), GAP + r * (th + GAP));
        lv_obj_set_size(tile_obj[i], tw, th);
        lv_image_set_scale(tile_img[i], scale);
        lv_obj_align(tile_img[i], LV_ALIGN_CENTER, 0, -label_h / 2);
        lv_obj_set_width(tile_lbl[i], tw - 12);
        lv_obj_set_size(tile_shine[i], tw, th / 2);
        lv_obj_align(tile_cl[i], LV_ALIGN_TOP_LEFT, 6, 6);
        lv_obj_align(tile_cr[i], LV_ALIGN_TOP_RIGHT, -6, 6);
    }
}

static void draw_nav (void)
{
    if(g_pages <= 1) {
        lv_obj_add_flag(nav, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(nav, LV_OBJ_FLAG_HIDDEN);
    char buf[48];
    if(page_title[cur_page].length())
        snprintf(buf, sizeof(buf), "%s", page_title[cur_page].c_str());
    else
        snprintf(buf, sizeof(buf), "%d / %d", cur_page + 1, g_pages);
    lv_label_set_text(nav_title, buf);
}

static void draw_page (void)
{
    if(!page_obj)
        return;
    place_tiles();
    for(int i = 0; i < MAX_TILES; i++)
        if(i < g_cols * g_rows)
            draw_tile(i);
    draw_nav();
}

// a new page: with the build effect the tiles fade in one after the other
static void show_page (void)
{
    draw_page();
    if(!opt_build)
        return;
    int n = 0;
    for(int i = 0; i < g_cols * g_rows && i < MAX_TILES; i++)
        if(!lv_obj_has_flag(tile_obj[i], LV_OBJ_FLAG_HIDDEN))
            lv_obj_fade_in(tile_obj[i], 160, 35 * n++);
}

static void draw_wait (void)
{
    // Called 4 times a second. LVGL redraws an object on every flag change and label text, even an unchanged
    // one, and the waiting box covers the screen: that was 2.2 million px/s while waiting, enough load for
    // video underruns. So flags only when the state changes, the text only when it changes.
    static bool wait_shown = false;
    static char shown[160] = "";
    bool ok = pc_ok() && g_pages > 0;
    if(ok != drawn_ok || ok == wait_shown) {    // drawn_ok = false elsewhere forces this
        drawn_ok = ok;
        wait_shown = !ok;
        lv_obj_update_flag(wait_box, LV_OBJ_FLAG_HIDDEN, ok);
        lv_obj_update_flag(grid, LV_OBJ_FLAG_HIDDEN, !ok);
        lv_obj_update_flag(vol_box, LV_OBJ_FLAG_HIDDEN, !ok);
        lv_obj_update_flag(nav, LV_OBJ_FLAG_HIDDEN, !ok || g_pages <= 1);
        *shown = '\0';
    }
    if(ok)
        return;

    char buf[160];
    wifi_state_t st = wifi_home_state();
    if(pc_ok())
        strcpy(buf, "Big-Deck\nconnected, waiting for the layout ...");
    else if(!net_key.length())
        strcpy(buf, "Big-Deck\nNo connection to the PC-Deck app\nConnect the USB-C \"UART\" cable to the PC,\n"
                    "or set up WLAN: PC-Deck app > WLAN > \"Verbinden & koppeln\"");
    else if(st == Wifi_Connected)
        snprintf(buf, sizeof(buf), "Big-Deck\nwaiting for the PC-Deck app\n%s  %s", wifi_cfg.ssid, wifi_ip());
    else if(*wifi_cfg.ssid)
        snprintf(buf, sizeof(buf), "Big-Deck\nconnecting to '%s' ...", wifi_cfg.ssid);
    else
        strcpy(buf, "Big-Deck\nno home network set: PC-Deck app > WLAN (over USB)");
    if(strcmp(buf, shown)) {
        strlcpy(shown, buf, sizeof(shown));
        lv_label_set_text(wait_lbl, buf);
    }
}

static void osd_show (int pct, const char *text)
{
    lv_label_set_text(osd_lbl, text);
    lv_obj_update_flag(osd_bar, LV_OBJ_FLAG_HIDDEN, pct < 0);
    if(pct >= 0)
        lv_bar_set_value(osd_bar, constrain(pct, 0, 100), LV_ANIM_OFF);
    lv_obj_remove_flag(osd_box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(osd_box);
    osd_until = millis() + OSD_MS;
}

// ---------------------------------------------------------------- dimming

static uint8_t bri_normal (void)
{
    return prefs.getUChar("bri", 255);
}

static void wake_up (void)
{
    if(!dimmed)
        return;
    dimmed = false;
    trace("wake");
    lv_obj_add_flag(clock_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(date_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(batt_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_opa(wake_obj, LV_OPA_TRANSP, 0);
    if(!wake_hold)
        lv_obj_add_flag(wake_obj, LV_OBJ_FLAG_HIDDEN);
    display_backlight(mode_on ? bri_normal() * 100 / 255 : 100);
}

static void draw_clock (void)
{
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    if(t.tm_min == clock_min)
        return;
    clock_min = t.tm_min;
    static const char *days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    lv_label_set_text_fmt(clock_lbl, "%02d:%02d", t.tm_hour, t.tm_min);
    lv_label_set_text_fmt(date_lbl, "%s  %02d.%02d.%04d", days[t.tm_wday], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);

    // battery at the place of the status bar one, grey; green from BATT_GREEN_V on (really full)
    if(!battery_present()) {
        lv_label_set_text(batt_lbl, "");
        return;
    }
    int p = battery_percent();
    const char *sym = p >= 90 ? LV_SYMBOL_BATTERY_FULL : p >= 60 ? LV_SYMBOL_BATTERY_3 : p >= 35 ? LV_SYMBOL_BATTERY_2
                    : p >= 10 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    int m = battery_minutes();
    int mv = (int)(battery_volts() * 1000.0f + 0.5f);  // the voltage too, only here on the clock screen
    if(m >= 0)
        lv_label_set_text_fmt(batt_lbl, "%s %d%%  %d,%03dV  %d:%02d", sym, p, mv / 1000, mv % 1000, m / 60, m % 60);
    else
        lv_label_set_text_fmt(batt_lbl, "%s %d%%  %d,%03dV", sym, p, mv / 1000, mv % 1000);
    bool full = battery_volts() >= BATT_GREEN_V;
    lv_obj_set_style_text_color(batt_lbl, lv_color_hex(full ? COL_FULL : COL_DIM), 0);
}

static void dim_down (void)
{
    dimmed = true;
    trace("dim");
    display_backlight(max(1, dim_bri * 100 / 255));
    bool clock = CLOCK && opt_clock && wifi_time_valid();
    lv_obj_set_style_bg_opa(wake_obj, clock ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_update_flag(clock_lbl, LV_OBJ_FLAG_HIDDEN, !clock);
    lv_obj_update_flag(date_lbl, LV_OBJ_FLAG_HIDDEN, !clock);
    lv_obj_update_flag(batt_lbl, LV_OBJ_FLAG_HIDDEN, !clock);
    clock_min = -1;
    if(clock)
        draw_clock();
    lv_obj_remove_flag(wake_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(wake_obj);
}

// the first touch only wakes: the wake layer takes the whole press and goes away on release
static void wake_event (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_PRESSED) {
        wake_hold = true;
        wake_up();
    } else if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        wake_hold = false;
        if(!dimmed)
            lv_obj_add_flag(wake_obj, LV_OBJ_FLAG_HIDDEN);
    }
}

// after the time from the app (OPT)
static void dim_poll (void)
{
    uint32_t ms = dim_ms;

    if(battery_logging())       // discharge log: the same load all the time
        ms = 0;
    if(!ms) {
        wake_up();
        return;
    }
    uint32_t idle = min(lv_display_get_inactive_time(NULL), millis() - enc_active);
    if(!dimmed && !wake_hold && idle >= ms)
        dim_down();
    else if(dimmed && !lv_obj_has_flag(clock_lbl, LV_OBJ_FLAG_HIDDEN))
        draw_clock();
}

// OPT <build 0/1> <dim s|0> <dim brightness> <clock 0/1> [<block world 0/1> <figures 0/1>], kept in the NVS
static void apply_opt (const char *line, bool save)
{
    int b = 0, sec = 0, bd = 25, c = 0, wo = 1, wa = 1;
    sscanf(line, "%d %d %d %d %d %d", &b, &sec, &bd, &c, &wo, &wa);
    opt_build = b;
    dim_ms = sec > 0 ? (uint32_t)sec * 1000 : 0;
    dim_bri = constrain(bd, 1, 255);
    opt_clock = c;
    if(dimmed && mode_on) {
        if(!dim_ms)
            wake_up();
        else
            display_backlight(max(1, dim_bri * 100 / 255));
    }
    if(save) {
        char norm[48];
        snprintf(norm, sizeof(norm), "%d %d %d %d %d %d", b, sec, bd, c, wo, wa);
        if(prefs.getString("opt", "") != norm)
            trace("flash opt"), prefs.putString("opt", norm);
    }
}

// ---------------------------------------------------------------- touch

static void ask_delete (int i)
{
    ask_tile = i;
    lv_obj_remove_flag(ask_box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(ask_box);
}

// accent frame on place t of the grid, -1 = none
static void drag_show (int t)
{
    if(t == drag_target)
        return;
    drag_target = t;
    if(t < 0) {
        lv_obj_add_flag(drag_box, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    int cols = max(g_cols, 1), rows = max(g_rows, 1);
    int tw = (GRID_W - GAP * (cols + 1)) / cols, th = (grid_h() - GAP * (rows + 1)) / rows;
    int c = t % cols, r = t / cols;
    lv_obj_set_pos(drag_box, GAP + c * (tw + GAP), GAP + r * (th + GAP));
    lv_obj_set_size(drag_box, tw, th);
    lv_obj_remove_flag(drag_box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(drag_box);
}

// place of the grid under the finger, -1 outside the grid (the page bar is no target)
static int slot_under (const lv_point_t &p)
{
    lv_area_t g;
    lv_obj_get_coords(grid, &g);
    int x = p.x - g.x1, y = p.y - g.y1, w = lv_area_get_width(&g), h = lv_area_get_height(&g);
    int cols = max(g_cols, 1), rows = max(g_rows, 1);
    if(x < 0 || y < 0 || x >= w || y >= h)
        return -1;
    int t = (y * rows / h) * cols + x * cols / w;
    return t < MAX_TILES ? t : -1;
}

static void tile_event (lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);

    if(!pc_ok() || ask_tile >= 0)
        return;

    lv_point_t p = { 0, 0 };
    if(lv_indev_active())
        lv_indev_get_point(lv_indev_active(), &p);

    if(code == LV_EVENT_PRESSED) {
        down_tile = i;
        down_since = millis();
        down_pt = p;
        long_sent = delete_armed = dragging = false;
        drag_show(-1);
        tile_frame(i, true, false);
    } else if(code == LV_EVENT_PRESSING && down_tile == i) {
        uint32_t held = millis() - down_since;
        if(!long_sent && held >= LONG_MS) {
            long_sent = true;
            tile_frame(i, true, true);
        }
        // from 0.6 s on and half a tile away: drag (stored tiles only, same page)
        if(long_sent && find_tile(cur_page, i)) {
            int cols = max(g_cols, 1), rows = max(g_rows, 1);
            if(!dragging && (abs(p.x - down_pt.x) > GRID_W / cols / 2 || abs(p.y - down_pt.y) > grid_h() / rows / 2))
                dragging = true;
            if(dragging) {
                int t = slot_under(p);
                drag_show(t == i ? -1 : t);
            }
        }
        if(!dragging && !delete_armed && held >= DELETE_MS && find_tile(cur_page, i)) {
            delete_armed = true;
            tile_frame(i, true, true);
            down_tile = -1;
            ask_delete(i);
        }
    } else if(code == LV_EVENT_RELEASED && down_tile == i) {
        if(dragging) {      // moved: the app swaps the tiles and sends both places again (TSET/TDEL)
            int t = drag_target;
            drag_show(-1);
            if(t >= 0)
                io->printf("MOVE %d %d %d\n", cur_page, i, t);
        } else if(long_sent)
            io->printf("LONG %d %d\n", cur_page, i);
        else if(tap_xy) {
            // where the finger came down, in percent of the tile (0..99, x left to right, y top down)
            lv_area_t a;
            lv_obj_get_coords((lv_obj_t *)lv_event_get_current_target(e), &a);
            int w = max((int)lv_area_get_width(&a), 1), h = max((int)lv_area_get_height(&a), 1);
            int x = constrain((int)((down_pt.x - a.x1) * 100 / w), 0, 99);
            int y = constrain((int)((down_pt.y - a.y1) * 100 / h), 0, 99);
            io->printf("PRESS %d %d %d %d\n", cur_page, i, x, y);
        } else
            io->printf("PRESS %d %d\n", cur_page, i);
        down_tile = -1;
        long_sent = dragging = false;
        tile_frame(i, false, false);
    } else if(code == LV_EVENT_PRESS_LOST && down_tile == i) {
        down_tile = -1;
        long_sent = dragging = false;
        drag_show(-1);
        tile_frame(i, false, false);
    }
}

// PC buttons: while one is held its colour rises from below, after SYS_HOLD_MS "SYS <cmd>" goes to the app
static void sys_show (int i, int pct)
{
    int h = lv_obj_get_height(sys_btn[i]);
    lv_obj_set_height(sys_fill[i], h * pct / 100);
    lv_obj_align(sys_fill[i], LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_update_flag(sys_fill[i], LV_OBJ_FLAG_HIDDEN, pct <= 0);
}

static void sys_tick (lv_timer_t *t)
{
    if(sys_held < 0) {
        lv_timer_pause(sys_timer);
        return;
    }
    uint32_t held = millis() - sys_since;
    sys_show(sys_held, min(held * 100 / SYS_HOLD_MS, (uint32_t)100));
    if(held >= SYS_HOLD_MS && !sys_sent) {
        sys_sent = true;
        if(pc_ok()) {
            io->printf("SYS %s\n", sys_cmd[sys_held]);
            beep(1, 60, 0);
        }
    }
}

static void sys_event (lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);

    if(code == LV_EVENT_PRESSED) {
        sys_held = i;
        sys_since = millis();
        sys_sent = false;
        lv_timer_resume(sys_timer);
    } else if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if(sys_held == i) {
            sys_held = -1;
            sys_show(i, 0);
        }
    }
}

static void nav_event (lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);

    if(!pc_ok() || g_pages <= 1 || ask_tile >= 0)
        return;
    cur_page = (cur_page + dir + g_pages) % g_pages;
    clear_live();
    show_page();
    io->printf("SHOW %d\n", cur_page);      // the app sends the live tiles of this page
}

static void ask_event (lv_event_t *e)
{
    bool yes = (bool)(intptr_t)lv_event_get_user_data(e);

    if(ask_tile >= 0 && yes && pc_ok())
        io->printf("DEL %d %d\n", cur_page, ask_tile);
    if(ask_tile >= 0) {
        delete_armed = false;
        tile_frame(ask_tile, false, false);
    }
    ask_tile = -1;
    lv_obj_add_flag(ask_box, LV_OBJ_FLAG_HIDDEN);
}

// ---------------------------------------------------------------- encoder

static volatile int32_t enc_count = 0;
static volatile uint8_t enc_state = 0;

static void IRAM_ATTR enc_isr (void)
{
    // Gray code: old and new state of A/B -> -1, 0 or +1 (invalid jumps do not count)
    static const int8_t step[16] = { 0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0 };
    uint8_t ab = (gpio_get_level((gpio_num_t)PIN_ENC_A) << 1) | gpio_get_level((gpio_num_t)PIN_ENC_B);
    enc_state = ((enc_state << 2) | ab) & 0x0F;
    enc_count += step[enc_state];
}

static void encoder_begin (void)
{
    if(!ENCODER)
        return;
    pinMode(PIN_ENC_A, INPUT_PULLUP);
    pinMode(PIN_ENC_B, INPUT_PULLUP);
    pinMode(PIN_ENC_SW, INPUT_PULLUP);
    enc_state = (digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B);
    attachInterrupt(digitalPinToInterrupt(PIN_ENC_A), enc_isr, CHANGE);
    attachInterrupt(digitalPinToInterrupt(PIN_ENC_B), enc_isr, CHANGE);
}

static void encoder_poll (void)
{
    static bool sw_raw = false, sw_down = false, sw_turned = false;
    static uint32_t sw_change = 0, sw_since = 0, last_send = 0;
    if(!ENCODER)
        return;
    uint32_t now = millis();
    bool report = mode_on && pc_ok();

    // push button, debounced 20 ms
    bool raw = digitalRead(PIN_ENC_SW) == LOW;
    if(raw != sw_raw) {
        sw_raw = raw;
        sw_change = now;
    }
    if(now - sw_change >= 20) {
        if(raw && !sw_down) {
            sw_down = true;
            sw_turned = dimmed;     // waking press: its release reports nothing
            sw_since = now;
            enc_active = now;
            wake_up();
        } else if(!raw && sw_down) {
            sw_down = false;
            if(report && !sw_turned)
                io->println(now - sw_since >= KNOB_LONG_MS ? "KNOBLONG" : "KNOB");
        }
    }

    // turns, sent together every ENC_SEND_MS; a started detent stays
    if(now - last_send < ENC_SEND_MS)
        return;
    noInterrupts();
    int32_t detents = enc_count / ENC_STEPS;
    enc_count -= detents * ENC_STEPS;
    interrupts();
    if(detents == 0)
        return;
    last_send = now;
    enc_active = now;
    if(dimmed) {                // the first turn only wakes
        wake_up();
        return;
    }
    if(ENC_REVERSE)
        detents = -detents;
    if(sw_down)
        sw_turned = true;       // turned while pressed: the release is not a press
    if(report)
        io->printf(sw_down ? "ROTP %+d\n" : "ROT %+d\n", (int)detents);
}

// ---------------------------------------------------------------- protocol

static void handle_wifi (char *arg)
{
    if(!strcmp(arg, "STATUS")) {
        bool conn = wifi_home_state() == Wifi_Connected;
        io->printf("WIFI %d %d %s %s %d %d\n", net_key.length() ? 1 : 0, conn ? 1 : 0, conn ? wifi_ip() : "-",
                   *wifi_cfg.ssid ? to_hex(wifi_cfg.ssid).c_str() : "-", wifi_home_state() != Wifi_Off ? 1 : 0,
                   millis() - last_serial < USB_DATA_MS ? 1 : 0);
        io->println("ACK");
    } else if(!strcmp(arg, "SCAN")) {
        wifi_scan_start();
        int n = -1;
        for(uint32_t t0 = millis(); (n = wifi_scan_result()) < 0 && n != WIFI_SCAN_ERROR && millis() - t0 < 10000; )
            delay(50);
        for(int k = 0; k < n; k++)
            io->printf("NET -60 0 %s\n", to_hex(wifi_scan_ssid(k)).c_str());     // signal and security not kept
        io->println("ACK");
    } else if(from_net)
        io->println("ERR usb");     // set up only over USB
    else if(!strncmp(arg, "SET ", 4)) {
        char ssid[80] = { 0 }, pass[140] = { 0 }, key[80] = { 0 };
        if(sscanf(arg + 4, "%79s %139s %79s", ssid, pass, key) != 3) {
            io->println("ERR wifi");
            return;
        }
        // the home network of the display: the same one the app chose; "-" (empty field in the app) for the
        // network already set keeps its stored password
        bool keep = !strcmp(pass, "-") && from_hex(ssid) == wifi_cfg.ssid;
        strlcpy(wifi_cfg.ssid, from_hex(ssid).c_str(), sizeof(wifi_cfg.ssid));
        if(!keep)
            strlcpy(wifi_cfg.pass, strcmp(pass, "-") ? from_hex(pass).c_str() : "", sizeof(wifi_cfg.pass));
        wifi_cfg.enabled = true;
        wifi_apply();
        net_key = key;
        trace("flash key");
        prefs.putString("key", net_key);
        io->println("ACK");
    } else if(!strcmp(arg, "RESET")) {     // another PC: forget the pairing (the home network stays)
        net_key = "";
        prefs.putString("key", net_key);
        io->println("ACK");
    } else if(!strncmp(arg, "EN ", 3)) {
        wifi_cfg.enabled = atoi(arg + 3) != 0;
        wifi_apply();
        io->println("ACK");
    } else
        io->println("ERR wifi");
}

static void handle_line (char *line)
{
    // the command word, for live tiles also page and place
    size_t w = strcspn(line, " ");
    if(!strncmp(line, "UPD ", 4)) {
        int up = -1, ui = -1;
        sscanf(line + 4, "%d %d", &up, &ui);
        trace("pc UPD %d %d", up, ui);
    } else
        trace("pc %.*s", (int)min(w, (size_t)12), line);
    last_pc = millis();
    pc_seen = true;

    if(!strncmp(line, "HELLO", 5)) {
        tap_xy = false;     // until the app asks again with TAPXY 1
        // fields as Deck 1/2: fw, size, id, layout hash, page drawn at once, design hash, IP
        io->printf("DECK %s %d %d %s %s 1 %s %s\n", DECK_FW, DECK_W, DECK_H, deck_id.c_str(), g_hash.c_str(),
                   theme.on ? theme.hash.c_str() : "none",
                   wifi_home_state() == Wifi_Connected ? wifi_ip() : "-");
    } else if(!strncmp(line, "TAPXY ", 6)) {
        tap_xy = atoi(line + 6) != 0;
        io->println("ACK");
    } else if(!strncmp(line, "BEGIN ", 6)) {
        char hash[64] = { 0 };
        if(sscanf(line + 6, "%d %d %d %63s", &p_cols, &p_rows, &p_pages, hash) != 4) {
            io->println("ERR begin");
            return;
        }
        p_cols = constrain(p_cols, 1, MAX_COLS);
        p_rows = constrain(p_rows, 1, MAX_ROWS);
        p_pages = constrain(p_pages, 0, MAX_PAGES);
        p_hash = hash;
        pending.clear();
        for(auto &t : page_title)
            t = "";
        clear_store();
        clear_live();
        io->println("ACK");
    } else if(!strncmp(line, "TILE ", 5)) {
        int p, i, ic, off = 0;
        if(sscanf(line + 5, "%d %d %d %n", &p, &i, &ic, &off) < 3) {
            io->println("ERR tile");
            return;
        }
        tile_t t { (uint8_t)p, (uint8_t)i, (ic & 1) != 0, (ic & 2) != 0, off > 0 ? String(line + 5 + off) : String("") };
        t.label.trim();
        pending.push_back(t);
        io->println("ACK");
    } else if(!strncmp(line, "ICONZ ", 6)) {      // only packed icons (the app sends ICONZ to every deck fw >= 22)
        bool z = true;
        int p, i, n;
        if(sscanf(line + (z ? 6 : 5), "%d %d %d", &p, &i, &n) != 3 || n <= 0 || n > ICON_BYTES || (z && n == ICON_BYTES) ||
            (!z && n != ICON_BYTES)) {
            io->println(z ? "ERR iconz" : "ERR icon");
            return;
        }
        if(read_exact(z_buf, n) != (size_t)n) {
            io->println("ERR short");
            return;
        }
        if(z && !unpack_icon(z_buf, n, icon_buf)) {
            io->println("ERR iconz");
            return;
        }
        trace("flash icon %d %d", p, i);
        File f = LittleFS.open(icon_path(p, i), "w");
        if(!f) {
            io->println("ERR fs");
            return;
        }
        size_t w = f.write(z_buf, n);
        f.close();
        io->println(w == (size_t)n ? "ACK" : "ERR full");
    } else if(!strcmp(line, "END")) {
        tiles = pending;
        pending.clear();
        g_cols = p_cols;
        g_rows = p_rows;
        g_pages = p_pages;
        g_hash = p_hash;
        save_layout();
        if(cur_page >= g_pages)
            cur_page = 0;
        drawn_ok = false;
        show_page();
        io->println("ACK");
    } else if(!strncmp(line, "TSET ", 5) || !strncmp(line, "TDEL ", 5)) {
        bool del = line[1] == 'D';
        int p, i, ic = 0, off = 0;
        int n = del ? sscanf(line + 5, "%d %d", &p, &i) : sscanf(line + 5, "%d %d %d %n", &p, &i, &ic, &off);
        if(n < (del ? 2 : 3) || p < 0 || p >= g_pages || i < 0 || i >= g_cols * g_rows) {
            io->println("ERR tset");
            return;
        }
        for(size_t k = 0; k < tiles.size(); k++)
            if(tiles[k].page == p && tiles[k].idx == i) {
                tiles.erase(tiles.begin() + k);
                break;
            }
        if(del || !(ic & 1))
            LittleFS.remove(icon_path(p, i));
        if(!del) {
            tile_t t { (uint8_t)p, (uint8_t)i, (ic & 1) != 0, (ic & 2) != 0, off > 0 ? String(line + 5 + off) : String("") };
            t.label.trim();
            tiles.push_back(t);
        }
        save_layout();
        if(p == cur_page) {
            live[i].used = false;
            draw_tile(i);
        }
        io->println("ACK");
    } else if(!strncmp(line, "LHASH ", 6)) {
        char hash[64] = { 0 };
        sscanf(line + 6, "%63s", hash);
        g_hash = hash;
        save_layout();
        io->println("ACK");
    } else if(!strncmp(line, "UPD ", 4)) {
        // live tile, RAM only, visible page only: UPD <page> <place> <icon 0/1/2> [<bytes>] <text>
        int p, i, ic, off = 0, n = ICON_BYTES;
        if(sscanf(line + 4, "%d %d %d %n", &p, &i, &ic, &off) < 3 || i < 0 || i >= MAX_TILES) {
            io->println("ERR upd");
            return;
        }
        if(ic == 2) {
            int off2 = 0;
            if(sscanf(line + 4 + off, "%d %n", &n, &off2) < 1 || n <= 0 || n >= ICON_BYTES) {
                io->println("ERR upd");
                return;
            }
            off += off2;
        }
        live_t &l = live[i];
        if(ic) {
            if(l.cap < n) {
                free(l.buf);
                l.buf = (uint8_t *)ps_malloc(n);
                l.cap = l.buf ? n : 0;
            }
            uint8_t *dst = l.buf ? l.buf : z_buf;
            if(read_exact(dst, n) != (size_t)n) {
                io->println("ERR short");
                return;
            }
            if(!l.buf) {
                io->println("ERR mem");
                return;
            }
            l.len = n;
        }
        if(p == cur_page && g_pages > 0) {
            l.used = true;
            l.icon = ic != 0;
            l.label = off > 0 ? String(line + 4 + off) : String("");
            l.label.trim();
            draw_tile(i);
        }
        io->println("ACK");
    } else if(!strncmp(line, "CLR ", 4)) {
        int p, i;
        if(sscanf(line + 4, "%d %d", &p, &i) != 2 || i < 0 || i >= MAX_TILES) {
            io->println("ERR clr");
            return;
        }
        if(p == cur_page && live[i].used) {
            live[i].used = false;
            draw_tile(i);
        }
        io->println("ACK");
    } else if(!strcmp(line, "CURPAGE")) {
        io->printf("CURPAGE %d\n", cur_page);
        io->println("ACK");
    } else if(!strncmp(line, "TITLE ", 6)) {
        int p = -1, off = 0;
        if(sscanf(line + 6, "%d %n", &p, &off) < 1 || p < 0 || p >= MAX_PAGES || off == 0) {
            io->println("ERR title");
            return;
        }
        String t = strcmp(line + 6 + off, "-") ? from_hex(line + 6 + off) : String("");
        t.trim();
        if(t.length() > 28)
            t = t.substring(0, 28);
        if(t != page_title[p]) {
            page_title[p] = t;
            if(p == cur_page)
                draw_nav();
        }
        io->println("ACK");
    } else if(!strncmp(line, "PAGE ", 5)) {
        int p = atoi(line + 5);
        if(p >= 0 && p < g_pages && p != cur_page) {
            cur_page = p;
            clear_live();
            show_page();
        }
        io->println("ACK");
    } else if(!strncmp(line, "BRI ", 4)) {
        int b = constrain(atoi(line + 4), 5, 255);
        if(bri_normal() != b)                   // flash only for a new value
            trace("flash bri"), prefs.putUChar("bri", (uint8_t)b);
        if(mode_on)
            display_backlight(b * 100 / 255);
        io->println("ACK");
    } else if(!strncmp(line, "VOL ", 4)) {
        // volume from the PC: shown in the square below the PC buttons (no slider since FW 43)
        vol_now = constrain(atoi(line + 4), 0, 100);
        vol_show();
        io->println("ACK");
    } else if(!strncmp(line, "MUTE ", 5)) {
        vol_muted = atoi(line + 5) != 0;
        vol_show();
        io->println("ACK");
    } else if(!strncmp(line, "OSD ", 4)) {
        char *p = line + 4;
        int pct = *p == '-' ? -1 : atoi(p);
        char *sp = strchr(p, ' ');
        if(mode_on)
            osd_show(pct, sp ? sp + 1 : "");
        io->println("ACK");
    } else if(!strncmp(line, "IMG ", 4)) {
        // IMG <boot|page> <bytes>, then DATA blocks and IMGEND; the boot image is read and thrown away
        char name[8] = { 0 };
        unsigned n = 0;
        sscanf(line + 4, "%7s %u", name, &n);
        if(img_file)
            img_file.close();
        img_left = n;
        img_discard = !strcmp(name, "boot");
        if(!img_discard && (strcmp(name, "page") || n != PAGE_BYTES)) {
            img_left = 0;
            io->println("ERR img");
            return;
        }
        if(!img_discard)
            trace("flash page image"), img_file = LittleFS.open(PAGE_FILE ".tmp", "w");
        io->println(img_discard || img_file ? "ACK" : "ERR fs");
    } else if(!strncmp(line, "DATA ", 5)) {
        // at most 4096 bytes; ACK after writing = flow control
        unsigned n = atoi(line + 5);
        if(!(img_file || img_discard) || n == 0 || n > 4096 || n > img_left) {
            io->println("ERR data");
            return;
        }
        if(read_exact(blk, n) != n) {
            io->println("ERR short");
            return;
        }
        if(img_file)
            img_file.write(blk, n);
        img_left -= n;
        io->println("ACK");
    } else if(!strcmp(line, "IMGEND")) {
        if(img_discard) {
            img_discard = false;
            io->println(img_left ? "ERR imgend" : "ACK");
            return;
        }
        if(!img_file || img_left) {
            if(img_file)
                img_file.close();
            io->println("ERR imgend");
            return;
        }
        img_file.close();
        LittleFS.remove(PAGE_FILE);
        LittleFS.rename(PAGE_FILE ".tmp", PAGE_FILE);
        if(theme.on) {
            load_page_image();
            apply_theme();
        }
        io->println("ACK");
    } else if(!strncmp(line, "THEME ", 6)) {
        // THEME off | THEME <hash> <tile top> <tile bottom> <border top> <border bottom> <style> <opacity>
        if(!strcmp(line + 6, "off")) {
            LittleFS.remove(THEME_FILE);
            theme = theme_t();
        } else {
            trace("flash theme");
            File f = LittleFS.open(THEME_FILE, "w");
            if(f) {
                f.println(line + 6);
                f.close();
            }
            load_theme();
        }
        clear_live();
        apply_theme();
        draw_page();
        io->println("ACK");
    } else if(!strncmp(line, "OPT ", 4)) {
        apply_opt(line + 4, true);
        io->println("ACK");
    } else if(!strncmp(line, "TIME ", 5)) {
        // UTC from the app; the display keeps its own time zone. Only a missing or wrong clock is set.
        unsigned long u = 0;
        sscanf(line + 5, "%lu", &u);
        time_t now = time(NULL);
        if(u > 1700000000UL && (!wifi_time_valid() || labs((long)(now - (time_t)u)) > 2)) {
            struct timeval tv = { (time_t)u, 0 };
            settimeofday(&tv, NULL);
            clock_min = -1;
        }
        io->println("ACK");
    } else if(!strncmp(line, "WIFI ", 5))
        handle_wifi(line + 5);
    else if(!strcmp(line, "LOGO"))
        io->printf("LOGO %s %s 0\nACK\n", to_hex("grblHAL").c_str(), to_hex("Big-Deck").c_str());
    else if(!strcmp(line, "WSTAT")) {
        io->printf("WSTAT %d 0 0 0 %lu %d\n", WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0,
                   (unsigned long)(millis() / 1000), (int)esp_reset_reason());
        io->println("ACK");
    } else
        // PING, NAME, CAL: accepted, nothing to do
        io->println("ACK");
}

// one line from a channel; console lines (lower case) go to the console
static void dispatch (char *line, bool net)
{
    if(!net && !(*line >= 'A' && *line <= 'Z')) {
        if(console_cb)
            console_cb(line);
        return;
    }
    if(net) {
        io = &net_client;
        in = &net_client;
    } else {
        io = &Serial;
        in = &Serial;
        last_serial = millis();
    }
    from_net = net;
    via_net = net;
    handle_line(line);
}

static void serial_poll (void)
{
    static char line[256];
    static size_t len = 0;

    while(Serial.available()) {
        char c = Serial.read();
        if(c == '\n' || c == '\r') {
            if(len) {
                line[len] = '\0';
                len = 0;
                dispatch(line, false);
            }
        } else if(len < sizeof(line) - 1)
            line[len++] = c;
    }
}

static void net_poll (void)
{
    static char buf[256];
    static size_t len = 0;

    if(wifi_home_state() != Wifi_Connected) {
        if(net_started) {
            if(net_client)
                net_client.stop();
            net_server.end();
            disc.stop();
            net_started = false;
            net_auth = false;
        }
        return;
    }
    if(!net_started) {
        net_server.begin();
        net_server.setNoDelay(true);
        disc.begin(DISC_PORT);
        net_started = true;
    }

    bool busy = net_client.connected() && net_auth && millis() - net_last < PC_TIMEOUT_MS;
    if(disc.parsePacket() > 0) {
        char b[16] = { 0 };
        disc.read(b, sizeof(b) - 1);
        if(!strncmp(b, "PCDECK?", 7)) {
            disc.beginPacket(disc.remoteIP(), disc.remotePort());
            disc.printf("PCDECK %s %d %s %d\n", deck_id.c_str(), NET_PORT, DECK_FW, busy ? 1 : 0);
            disc.endPacket();
        }
    }

    if(net_server.hasClient()) {
        WiFiClient c = net_server.accept();
        if(busy) {
            c.println("ERR busy");
            c.stop();
        } else {
            if(net_client)
                net_client.stop();
            net_client = c;
            net_client.setNoDelay(true);
            net_auth = false;
            net_nonce = "";
            len = 0;
            net_last = millis();
        }
    }
    if(!net_client.connected())
        return;
    if(!net_auth && millis() - net_last > 5000) {   // no login: not kept open
        net_client.stop();
        return;
    }

    while(net_client.available()) {
        int c = net_client.read();
        if(c < 0)
            break;
        if(c == '\n') {
            buf[len] = '\0';
            len = 0;
            net_last = millis();
            if(!net_auth) {     // AUTH1 <nonce_pc>, then AUTH2 <proof>
                if(net_key.length() && !net_nonce.length() && !strncmp(buf, "AUTH1 ", 6) && strlen(buf) <= 70) {
                    char n[33];
                    for(int i = 0; i < 4; i++)
                        snprintf(n + i * 8, 9, "%08lx", (unsigned long)esp_random());
                    net_nonce = n;
                    net_client.printf("CHAL %s %s\n", net_nonce.c_str(), hmac_hex(net_key, "D" + String(buf + 6)).c_str());
                    continue;
                }
                net_auth = net_nonce.length() && !strncmp(buf, "AUTH2 ", 6) &&
                           same_text(String(buf + 6), hmac_hex(net_key, "A" + net_nonce));
                net_nonce = "";
                net_client.println(net_auth ? "ACK" : "ERR auth");
                if(!net_auth) {
                    net_client.stop();
                    return;
                }
                continue;
            }
            dispatch(buf, true);
            if(!net_client.connected())
                return;
        } else if(c != '\r' && len < sizeof(buf) - 1)
            buf[len++] = (char)c;
    }
}

// ---------------------------------------------------------------- public

void deck_begin (void (*console)(char *line))
{
    console_cb = console;

    uint64_t mac = ESP.getEfuseMac();
    char id[13];
    snprintf(id, sizeof(id), "%04X%08X", (uint16_t)(mac >> 32), (uint32_t)mac);
    deck_id = id;

    prefs.begin("pcdeck", false);
    net_key = prefs.getString("key", "");

    icon_buf = (uint16_t *)ps_malloc(ICON_BYTES);
    z_buf = (uint8_t *)ps_malloc(ICON_BYTES);
    blk = (uint8_t *)ps_malloc(4096);

    String opt = prefs.getString("opt", "");
    if(opt.length())
        apply_opt(opt.c_str(), false);

    if(LittleFS.begin(true)) {
        load_layout();
        load_theme();
    } else
        Serial.println("Big-Deck: no file system");

    encoder_begin();
    Serial.printf("Big-Deck %s, id %s, %s, layout %dx%d, %d pages\n", DECK_FW, deck_id.c_str(),
                  net_key.length() ? "paired" : "not paired", g_cols, g_rows, g_pages);
}

void deck_poll (void)
{
    serial_poll();
    net_poll();
    encoder_poll();

    if(!page_obj)
        return;
    dim_poll();
    if(osd_until && (int32_t)(millis() - osd_until) >= 0) {
        osd_until = 0;
        lv_obj_add_flag(osd_box, LV_OBJ_FLAG_HIDDEN);
    }
    static uint32_t last = 0;
    if(millis() - last >= 250) {
        last = millis();
        draw_wait();
    }
}

static lv_obj_t *plain (lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int r)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, r, 0);
    return o;
}

static lv_obj_t *text (lv_obj_t *parent, const lv_font_t *font, uint32_t col, const char *s)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, s);
    return l;
}

static lv_obj_t *button (lv_obj_t *parent, int x, int y, int w, int h, const char *s, lv_event_cb_t cb, void *data)
{
    lv_obj_t *b = plain(parent, x, y, w, h, COL_TILE, 12);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(b, lv_color_hex(COL_ACCENT), LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, data);
    lv_obj_center(text(b, &lv_font_montserrat_24, COL_TEXT, s));
    return b;
}

void deck_ui (lv_obj_t *root, int y)
{
    area_y = y;
    area_h = DECK_H - y;

    page_obj = plain(root, 0, y, DECK_W, area_h, COL_BG, 0);

    // page image of a design: 470x270, stretched over the tile area
    page_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    page_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    page_dsc.header.w = PAGE_W;
    page_dsc.header.h = PAGE_H;
    page_dsc.header.stride = PAGE_W * 2;
    page_dsc.data_size = PAGE_BYTES;
    page_img = lv_image_create(page_obj);
    lv_obj_set_pos(page_img, 0, 0);
    lv_obj_set_size(page_img, GRID_W, area_h);
    lv_image_set_inner_align(page_img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_add_flag(page_img, LV_OBJ_FLAG_HIDDEN);

    grid = plain(page_obj, 0, 0, DECK_W, area_h, COL_BG, 0);

    for(int i = 0; i < MAX_TILES; i++) {
        lv_obj_t *t = plain(grid, 0, 0, 100, 100, COL_TILE, 14);
        lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLL_CHAIN);    // dragging a tile never scrolls a parent
        lv_obj_set_style_border_opa(t, LV_OPA_COVER, 0);
        lv_obj_add_event_cb(t, tile_event, LV_EVENT_ALL, (void *)(intptr_t)i);
        tile_obj[i] = t;

        tile_dsc[i].header.magic = LV_IMAGE_HEADER_MAGIC;
        tile_dsc[i].header.cf = LV_COLOR_FORMAT_RGB565A8;     // alpha plane: key colour see-through
        tile_dsc[i].header.w = ICON_SZ;
        tile_dsc[i].header.h = ICON_SZ;
        tile_dsc[i].header.stride = ICON_SZ * 2;
        tile_dsc[i].data_size = TILE_BYTES;
        tile_dsc[i].data = (const uint8_t *)ps_calloc(1, TILE_BYTES);

        // glass style: white shine on the upper half, fading out downwards
        tile_shine[i] = lv_obj_create(t);
        lv_obj_remove_style_all(tile_shine[i]);
        lv_obj_remove_flag(tile_shine[i], (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        lv_obj_set_style_radius(tile_shine[i], 14, 0);
        lv_obj_set_style_bg_color(tile_shine[i], lv_color_white(), 0);
        lv_obj_set_style_bg_grad_color(tile_shine[i], lv_color_white(), 0);
        lv_obj_set_style_bg_grad_dir(tile_shine[i], LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(tile_shine[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_main_opa(tile_shine[i], 60, 0);
        lv_obj_set_style_bg_grad_opa(tile_shine[i], 0, 0);
        lv_obj_add_flag(tile_shine[i], LV_OBJ_FLAG_HIDDEN);

        tile_img[i] = lv_image_create(t);
        lv_image_set_antialias(tile_img[i], true);
        lv_obj_remove_flag(tile_img[i], LV_OBJ_FLAG_CLICKABLE);
        tile_lbl[i] = text(t, &lv_font_montserrat_18, COL_TEXT, "");
        lv_label_set_long_mode(tile_lbl[i], LV_LABEL_LONG_DOT);
        for(lv_obj_t **c : { &tile_cl[i], &tile_cr[i] }) {
            *c = lv_image_create(t);
            lv_obj_remove_flag(*c, LV_OBJ_FLAG_CLICKABLE);     // the tap goes to the tile (PRESS with x/y)
            lv_obj_add_flag(*c, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_add_flag(t, LV_OBJ_FLAG_HIDDEN);
    }

    // target frame while a tile is dragged, also on an empty place
    drag_box = lv_obj_create(grid);
    lv_obj_remove_style_all(drag_box);
    lv_obj_remove_flag(drag_box, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_style_radius(drag_box, 14, 0);
    lv_obj_set_style_border_width(drag_box, 4, 0);
    lv_obj_set_style_border_color(drag_box, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_style_border_opa(drag_box, LV_OPA_COVER, 0);
    lv_obj_add_flag(drag_box, LV_OBJ_FLAG_HIDDEN);

    nav = plain(page_obj, 0, area_h - NAV_H, GRID_W, NAV_H, COL_BG, 0);
    button(nav, GAP, 4, 160, NAV_H - 10, LV_SYMBOL_LEFT, nav_event, (void *)(intptr_t)-1);
    button(nav, GRID_W - GAP - 160, 4, 160, NAV_H - 10, LV_SYMBOL_RIGHT, nav_event, (void *)(intptr_t)1);

    // PC buttons at the right edge: energy saving, restart, shut down, held SYS_HOLD_MS (sys_event)
    vol_box = plain(page_obj, GRID_W, 0, VOL_W, area_h, COL_BG, 0);
    int bw = VOL_W - 12, bh = (area_h - bw - (SYS_N + 2) * SYS_GAP) / SYS_N;     // the volume square below
    for(int i = 0; i < SYS_N; i++) {
        lv_obj_t *b = plain(vol_box, (VOL_W - bw) / 2, SYS_GAP + i * (bh + SYS_GAP), bw, bh, COL_TILE, 14);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(sys_col[i]), 0);
        lv_obj_set_style_border_opa(b, 150, 0);
        lv_obj_set_style_clip_corner(b, true, 0);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(b, sys_event, LV_EVENT_ALL, (void *)(intptr_t)i);
        sys_btn[i] = b;
        sys_fill[i] = plain(b, 0, 0, bw, 0, sys_col[i], 0);
        lv_obj_set_style_bg_opa(sys_fill[i], 150, 0);
        lv_obj_remove_flag(sys_fill[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(sys_fill[i], LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *sym;
        if(i == 0) {        // a crescent moon: thick open arc
            sym = lv_arc_create(b);
            lv_obj_remove_style(sym, NULL, LV_PART_KNOB);
            lv_obj_remove_flag(sym, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(sym, 34, 34);
            lv_arc_set_bg_angles(sym, 0, 0);
            lv_arc_set_rotation(sym, 0);
            lv_arc_set_angles(sym, 100, 350);
            lv_obj_set_style_arc_width(sym, 0, LV_PART_MAIN);
            lv_obj_set_style_arc_width(sym, 8, LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(sym, true, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(sym, lv_color_hex(sys_col[i]), LV_PART_INDICATOR);
        } else
            sym = text(b, &lv_font_montserrat_32, sys_col[i], i == 1 ? LV_SYMBOL_REFRESH : LV_SYMBOL_POWER);
        lv_obj_align(sym, LV_ALIGN_CENTER, 0, -24);
        lv_obj_t *l = text(b, &lv_font_montserrat_14, COL_TEXT, sys_text[i]);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 26);
    }
    // volume square at the bottom: symbol and value from VOL, display only
    lv_obj_t *vb = plain(vol_box, (VOL_W - bw) / 2, area_h - SYS_GAP - bw, bw, bw, COL_TILE, 14);
    lv_obj_remove_flag(vb, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(vb, 2, 0);
    lv_obj_set_style_border_color(vb, lv_color_hex(COL_VOL), 0);
    lv_obj_set_style_border_opa(vb, 150, 0);
    vol_sq = vb;
    vol_sym = text(vb, &lv_font_montserrat_24, COL_DIM, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vol_sym, LV_ALIGN_CENTER, 0, -14);
    vol_val = text(vb, &lv_font_montserrat_18, COL_TEXT, "--");
    lv_obj_align(vol_val, LV_ALIGN_CENTER, 0, 16);

    sys_timer = lv_timer_create(sys_tick, 30, NULL);
    lv_timer_pause(sys_timer);
    nav_title = text(nav, &lv_font_montserrat_24, COL_DIM, "");
    lv_obj_center(nav_title);

    wait_box = plain(page_obj, 0, 0, DECK_W, area_h, COL_BG, 0);
    lv_obj_add_flag(vol_box, LV_OBJ_FLAG_HIDDEN);
    wait_lbl = text(wait_box, &lv_font_montserrat_32, COL_DIM, "Big-Deck");
    lv_obj_center(wait_lbl);

    ask_box = plain(page_obj, (DECK_W - 520) / 2, (area_h - 220) / 2, 520, 220, 0x1E2028, 18);
    lv_obj_set_style_border_width(ask_box, 3, 0);
    lv_obj_set_style_border_color(ask_box, lv_color_hex(COL_LONG), 0);
    lv_obj_t *q = text(ask_box, &lv_font_montserrat_32, COL_TEXT, "Delete tile?");
    lv_obj_align(q, LV_ALIGN_TOP_MID, 0, 34);
    button(ask_box, 30, 130, 210, 64, "Cancel", ask_event, (void *)(intptr_t)0);
    lv_obj_t *del = button(ask_box, 280, 130, 210, 64, "Delete", ask_event, (void *)(intptr_t)1);
    lv_obj_set_style_bg_color(del, lv_color_hex(COL_LONG), 0);
    lv_obj_add_flag(ask_box, LV_OBJ_FLAG_HIDDEN);

    osd_box = plain(page_obj, (DECK_W - 560) / 2, (area_h - 140) / 2, 560, 140, 0x1E2028, 18);
    lv_obj_set_style_bg_opa(osd_box, 235, 0);
    osd_lbl = text(osd_box, &lv_font_montserrat_32, COL_TEXT, "");
    lv_obj_align(osd_lbl, LV_ALIGN_TOP_MID, 0, 24);
    osd_bar = lv_bar_create(osd_box);
    lv_obj_set_size(osd_bar, 460, 20);
    lv_obj_align(osd_bar, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_bar_set_range(osd_bar, 0, 100);
    lv_obj_add_flag(osd_box, LV_OBJ_FLAG_HIDDEN);

    // dimmed: on the top layer over everything, black with the clock or see-through; takes the waking touch
    wake_obj = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(wake_obj);
    lv_obj_set_size(wake_obj, DECK_W, DECK_H);
    lv_obj_remove_flag(wake_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(wake_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(wake_obj, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(wake_obj, LV_OPA_TRANSP, 0);
    lv_obj_add_event_cb(wake_obj, wake_event, LV_EVENT_ALL, NULL);
    // 120 px font of its own (digits and ':' only, tools/clockfont.py): a zoomed 48 px font was computed in
    // software on every redraw and loaded the PSRAM, which caused video underruns
    clock_lbl = text(wake_obj, &font_clock_120, COL_TEXT, "");
    lv_obj_align(clock_lbl, LV_ALIGN_CENTER, 0, -50);
    date_lbl = text(wake_obj, &lv_font_montserrat_32, COL_DIM, "");
    lv_obj_align(date_lbl, LV_ALIGN_CENTER, 0, 110);
    batt_lbl = text(wake_obj, &lv_font_montserrat_18, COL_DIM, "");
    lv_obj_set_style_text_align(batt_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_pos(batt_lbl, BATT_X, BATT_Y);                  // like the battery in the CNC status bar
    lv_obj_add_flag(batt_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(wake_obj, LV_OBJ_FLAG_HIDDEN);

    apply_theme();
    drawn_ok = true;    // draw_wait() sets the start state
    draw_page();
    draw_wait();
    display_backlight(bri_normal() * 100 / 255);
}

deck_link_t deck_link (void)
{
    return !pc_ok() ? Link_None : via_net ? Link_Wifi : Link_Usb;
}

bool deck_dimmed (void)
{
    return dimmed;
}

void deck_report (void)
{
    Serial.printf("Big-Deck %s, id %s, %s, app %s, layout %dx%d, %d pages, design %s\n", DECK_FW, deck_id.c_str(),
                  net_key.length() ? "paired" : "not paired",
                  deck_link() == Link_Usb ? "over USB" : deck_link() == Link_Wifi ? "over WiFi" : "not connected",
                  g_cols, g_rows, g_pages, theme.on ? theme.hash.c_str() : "none");
}
