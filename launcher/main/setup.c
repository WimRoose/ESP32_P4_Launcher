/*
 * First-start setup (docs/SETUP_PLAN.md, steps 1-6 and 10 of the flow):
 *
 *   Welcome -> Storage -> Time zone -> Network -> Clock -> Done
 *
 * Storage waits for an SD card or a USB drive and, with both, asks where apps go; the folders the
 * launcher and its emulators use are made there (only added, nothing is removed). Network is the
 * Wi-Fi list, or "connected by cable" with Ethernet. Clock is taken from the internet, or set by hand
 * on the home screen's "Date and time" screen. Finishing or skipping writes config/setup.txt on that
 * volume, so setup opens by itself only once (Settings -> Run setup, any time).
 *
 * One screen at a time, built when shown and deleted when left (LVGL lives in PSRAM). All of it runs
 * on the home task; DevLink only leaves a request (setup_devlink).
 */
#include "setup.h"
#include "home_ui.h"
#include "store.h"
#include "bsp.h"
#include "lx_common.h"
#include "lx_devlink.h"
#include "lx_net.h"
#include "lx_usbdisk.h"
#include "lx_update.h"
#include "lx_appstore.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "setup";

#pragma GCC diagnostic ignored "-Wformat-truncation"

enum { ST_WELCOME, ST_STORAGE, ST_TZ, ST_NET, ST_CLOCK, ST_UPDATE, ST_CHOOSE, ST_INSTALL, ST_DONE, ST_N };
static const char *const k_step_name[ST_N] = { "welcome", "storage", "time zone", "network", "clock",
                                               "update", "choose", "install", "done" };

#define SYNC_WAIT_US  15000000          /* NTP gets this long before the clock is set by hand */

/* The folders made on the chosen volume: the starter card's (SDcard/ in the repository). A new
 * emulator adds its ROM folder here. */
static const char *const k_folders[] = {
    "apps", "config", "saves", "roms",
    "roms/a26", "roms/a78", "roms/a800", "roms/col", "roms/doom", "roms/duke3d", "roms/gb", "roms/gba",
    "roms/gbc", "roms/gen", "roms/gg", "roms/lynx", "roms/neogeo", "roms/nes", "roms/pce", "roms/quake",
    "roms/sms", "roms/snes", "roms/spectrum",
};

static int s_step = -1;                 /* -1 = closed */
static lv_obj_t *s_scr;
static char s_vol[8];                   /* "/sd", "/usb", "/usb1".. ; "" = none chosen yet */
static bool s_vol_auto;                 /* only one volume: Storage was not shown */
static char s_folder_note[96];
static uint32_t s_usb_gen;
static bool s_sd_seen;

/* Network step */
static bool s_net_list;                 /* the Wi-Fi list (else the connected summary) */
static bool s_scanning;
static lv_obj_t *s_net_status, *s_net_rows;
static lx_net_ap_t s_aps[LX_NET_MAX_APS];
static char s_pick[33];
static bool s_joining;                  /* a network picked from the list: its join decides the screen */
static lx_net_state_t s_net_shown = (lx_net_state_t)-1;

/* Clock step */
static uint32_t s_sync_base;
static int64_t s_sync_since;           /* 0 = not asking */
static bool s_clock_saved;
static lv_obj_t *s_clock_now, *s_clock_note;

/* Time zone step */
static lv_obj_t *s_tz, *s_next;

/* Launcher update step */
#define RESUME_FILE "config/setup_resume.txt"   /* on the volume: setup goes on at Choose after the restart */
static int s_upd_phase;                 /* 0 waiting for the quiet check to end, 1 checking, 2 answered */
static bool s_upd_auto;                 /* nothing newer: the step was passed by itself */
static lv_obj_t *s_upd_note, *s_upd_skip;
static int s_boot_step;                 /* setup_wanted found a resume file */
static char s_boot_vol[8];

/* Choose and install */
static const char *const k_group[STORE_G_N] = {
    "Tools", "Emulators", "Games", "Free game data", "Education", "Productivity", "Community apps",
};
static store_entry_t *s_ent;            /* in PSRAM */
static int s_nent;
static bool s_tick[STORE_G_N];
static lv_obj_t *s_grp_row[STORE_G_N], *s_grp_box[STORE_G_N], *s_total, *s_install_btn;
static char (*s_inst_id)[32];           /* what was queued, in PSRAM */
static uint8_t *s_inst_seen;
static lv_obj_t **s_inst_label;
static int s_ninst, s_inst_ok, s_inst_failed;
static bool s_inst_end;
static lv_obj_t *s_inst_sum;
#define ENT_MAX (LX_APPSTORE_MAX + LX_APPSTORE_DATA_MAX)

static volatile int s_dl_run = -1;      /* DevLink "setup run N" */

static void show(int step);

/* â”€â”€ Volumes â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

static void usb_root(unsigned i, char *buf, size_t len)
{
    if (i == 0) snprintf(buf, len, "/usb");
    else snprintf(buf, len, "/usb%u", i);
}

static bool vol_mounted(const char *vol)
{
    if (!vol[0]) return false;
    if (!strcmp(vol, "/sd")) return bsp_sdcard_mounted();
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
        char r[8];
        usb_root(i, r, sizeof(r));
        lx_usbdisk_info_t u;
        lx_usbdisk_info_at(i, &u);
        if (u.mounted && !strcmp(vol, r)) return true;
    }
    return false;
}

static const char *vol_name(const char *vol)
{
    return !strcmp(vol, "/sd") ? "SD card" : "USB drive";
}

static uint64_t vol_free_bytes(const char *vol)
{
    uint64_t total = 0, free_b = 0;
    if (!strcmp(vol, "/sd")) {
        esp_vfs_fat_info("/sd", &total, &free_b);
        return free_b;
    }
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
        char r[8];
        usb_root(i, r, sizeof(r));
        lx_usbdisk_info_t u;
        lx_usbdisk_info_at(i, &u);
        if (u.mounted && !strcmp(vol, r)) return u.free_bytes;
    }
    return 0;
}

static void size_text(uint64_t b, char *out, size_t len)
{
    if (b >= 1000000000ull) snprintf(out, len, "%.1f GB", b / 1e9);
    else if (b >= 1000000) snprintf(out, len, "%u MB", (unsigned)(b / 1000000));
    else snprintf(out, len, "%u KB", (unsigned)((b + 999) / 1000));
}

/* "SD card   28.9 GB free", "USB drive KINGSTON   15.5 GB free" (a label or product tells two drives apart) */
static void vol_desc(const char *vol, char *out, size_t len)
{
    uint64_t total = 0, free_b = 0;
    char name[40] = "SD card";
    if (!strcmp(vol, "/sd")) {
        esp_vfs_fat_info("/sd", &total, &free_b);
    } else {
        for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
            char r[8];
            usb_root(i, r, sizeof(r));
            lx_usbdisk_info_t u;
            lx_usbdisk_info_at(i, &u);
            if (!u.mounted || strcmp(vol, r)) continue;
            free_b = u.free_bytes;
            snprintf(name, sizeof(name), "USB drive %s", u.label[0] ? u.label : u.product);
        }
    }
    char size[24];
    if (free_b >= 1000000000ull) snprintf(size, sizeof(size), "%.1f GB free", free_b / 1e9);
    else snprintf(size, sizeof(size), "%u MB free", (unsigned)(free_b / 1000000));
    snprintf(out, len, "%s   %s", name, size);
}

/* The mounted volumes, SD first */
static int volumes(char out[][8], int max)
{
    int n = 0;
    if (bsp_sdcard_mounted() && n < max) snprintf(out[n++], 8, "/sd");
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES && n < max; i++) {
        lx_usbdisk_info_t u;
        lx_usbdisk_info_at(i, &u);
        if (u.mounted) usb_root(i, out[n++], 8);
    }
    return n;
}

static void make_folders(const char *vol)
{
    int made = 0, failed = 0;
    for (size_t i = 0; i < sizeof(k_folders) / sizeof(k_folders[0]); i++) {
        char p[48];
        snprintf(p, sizeof(p), "%s/%s", vol, k_folders[i]);
        if (mkdir(p, 0775) == 0) made++;
        else if (errno != EEXIST) failed++;
    }
    ESP_LOGI(TAG, "folders on %s: %d made, %d failed", vol, made, failed);
    if (failed) snprintf(s_folder_note, sizeof(s_folder_note), LV_SYMBOL_WARNING " %d folders could not be made on the %s.",
                         failed, vol_name(vol));
    else if (made) snprintf(s_folder_note, sizeof(s_folder_note), LV_SYMBOL_OK " %d folders made on the %s.",
                            made, vol_name(vol));
    else snprintf(s_folder_note, sizeof(s_folder_note), LV_SYMBOL_OK " The %s has its folders.", vol_name(vol));
}

static void use_volume(const char *vol)
{
    snprintf(s_vol, sizeof(s_vol), "%s", vol);
    store_set_root(vol);
    make_folders(vol);
}

/* â”€â”€ Start and end â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

static bool marker_on(const char *vol)
{
    char p[40];
    struct stat st;
    snprintf(p, sizeof(p), "%s/config/setup.txt", vol);
    return stat(p, &st) == 0;
}

bool setup_wanted(void)
{
    if (home_after_error()) return false;
    char vols[1 + LX_USBDISK_MAX_DEVICES][8];
    int n = volumes(vols, 1 + LX_USBDISK_MAX_DEVICES);
    for (int i = 0; i < n; i++) {           /* restarted for a launcher update in the middle of setup */
        char p[48];
        snprintf(p, sizeof(p), "%s/" RESUME_FILE, vols[i]);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        unlink(p);
        s_boot_step = ST_CHOOSE;
        snprintf(s_boot_vol, sizeof(s_boot_vol), "%s", vols[i]);
        ESP_LOGI(TAG, "after the launcher update: going on at choose (%s)", vols[i]);
        return true;
    }
    if (home_app_count() > 0) return false;
    for (int i = 0; i < n; i++)
        if (marker_on(vols[i])) return false;
    ESP_LOGI(TAG, "no apps and no config/setup.txt: first start");
    return true;
}

static void close_setup(void)
{
    lv_obj_t *old = s_scr;
    s_scr = NULL;
    s_step = -1;
    s_sync_since = 0;
    show_home();
    if (old) lv_obj_delete(old);
}

/* done: finished, else skipped; either way written, so setup does not open by itself again */
static void finish(bool done)
{
    if (!vol_mounted(s_vol)) {               /* skipped before Storage: the volume the Store would use */
        char vols[1 + LX_USBDISK_MAX_DEVICES][8];
        s_vol[0] = 0;
        if (volumes(vols, 1 + LX_USBDISK_MAX_DEVICES) > 0) snprintf(s_vol, sizeof(s_vol), "%s", vols[0]);
    }
    if (vol_mounted(s_vol)) {
        char p[40];
        snprintf(p, sizeof(p), "%s/config", s_vol);
        mkdir(p, 0775);
        snprintf(p, sizeof(p), "%s/config/setup.txt", s_vol);
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "%s=%s\n", done ? "done" : "skipped", LX_LAUNCHER_VERSION);
            fclose(f);
        }
        ESP_LOGI(TAG, "%s, %s written", done ? "finished" : "skipped", p);
    } else {
        ESP_LOGI(TAG, "%s with no card or drive: nothing written", done ? "finished" : "skipped");
    }
    close_setup();
}

void setup_open(int step)
{
    if (step < 0 || step >= ST_N) step = 0;
    if (!step && s_boot_step) step = s_boot_step;
    s_boot_step = 0;
    for (int g = 0; g < STORE_G_N; g++) s_tick[g] = g == STORE_G_TOOLS;
    s_upd_auto = false;
    ESP_LOGI(TAG, "open at %s", k_step_name[step]);
    s_vol[0] = 0;
    s_vol_auto = false;
    s_folder_note[0] = 0;
    s_clock_saved = false;
    if (step > ST_STORAGE) {                 /* a later step: the volume as the Store would pick it */
        char vols[1 + LX_USBDISK_MAX_DEVICES][8];
        if (s_boot_vol[0] && vol_mounted(s_boot_vol)) use_volume(s_boot_vol);
        else if (volumes(vols, 1 + LX_USBDISK_MAX_DEVICES) > 0) use_volume(vols[0]);
        else step = ST_STORAGE;
        s_boot_vol[0] = 0;
    }
    show(step);
}

/* â”€â”€ Screen parts â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

static lv_obj_t *title(const char *text, const char *sub)
{
    char buf[48];
    lv_obj_t *t = ui_label(s_scr, &lv_font_montserrat_28, C_TEXT, text);
    lv_obj_set_pos(t, 24, 22);
    snprintf(buf, sizeof(buf), "Setup  %d / %d", s_step < ST_DONE ? s_step + 1 : ST_N, ST_N);
    lv_obj_t *n = ui_label(s_scr, &lv_font_montserrat_16, C_DIM, buf);
    lv_obj_align(n, LV_ALIGN_TOP_RIGHT, -24, 30);
    if (sub) {
        lv_obj_t *s = ui_label(s_scr, &lv_font_montserrat_20, C_DIM, sub);
        lv_label_set_long_mode(s, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s, 752 + ui_dx());
        lv_obj_set_pos(s, 24, 72);
    }
    return t;
}

static lv_obj_t *text(int y, const lv_font_t *font, lv_color_t c, const char *str)
{
    lv_obj_t *l = ui_label(s_scr, font, c, str);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 752 + ui_dx());
    lv_obj_set_pos(l, 24, y);
    return l;
}

/* Bottom row: left-hand buttons from x 24, right-hand ones end at the right margin */
static int s_left_x, s_right_x;
static lv_obj_t *button_left(const char *str, int w, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_button(s_scr, s_left_x, 412 + ui_dy(), w, str, cb);
    s_left_x += w + 16;
    ui_focus_add(b);
    return b;
}

static lv_obj_t *button_right(const char *str, int w, lv_event_cb_t cb)
{
    s_right_x -= w;
    lv_obj_t *b = ui_button(s_scr, s_right_x, 412 + ui_dy(), w, str, cb);
    s_right_x -= 16;
    ui_focus_add(b);
    return b;
}

static bool online(void);

static void go_back(void)
{
    int to = s_step - 1;
    if (s_step == ST_WELCOME) return;
    if (s_step == ST_INSTALL && store_queue_busy()) return;     /* Cancel first */
    if (s_step == ST_NET && s_net_list && lx_net_state() == LX_NET_CONNECTED) {   /* the list: the summary */
        s_net_list = false;
        show(ST_NET);
        return;
    }
    if (s_step == ST_DONE) to = online() ? ST_CHOOSE : ST_CLOCK;
    if (to == ST_UPDATE && s_upd_auto) to = ST_CLOCK;
    if (to == ST_STORAGE && s_vol_auto) to = ST_WELCOME;
    show(to);
}

static void on_back(lv_event_t *ev)  { go_back(); }
static void on_next(lv_event_t *ev)
{
    int to = s_step + 1;
    if (s_step == ST_CLOCK && !online()) to = ST_DONE;          /* no network: nothing to download */
    if (s_step == ST_CHOOSE) to = ST_DONE;                      /* Install goes to ST_INSTALL */
    show(to);
}
static void on_skip(lv_event_t *ev)  { finish(false); }
static void on_finish(lv_event_t *ev) { finish(true); }

/* â”€â”€ Steps â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

static void build_welcome(void)
{
    title("Welcome", NULL);
    text(110, &lv_font_montserrat_28, C_ACCENT, "Let's set up your board");
    text(170, &lv_font_montserrat_20, C_TEXT,
         "A few quick questions: where your apps are kept, your time zone, the network and the clock. "
         "Then pick the apps, emulators and games to download. You can run it again from Settings.");
    button_left("Skip setup", 180, on_skip);
    lv_obj_t *go = button_right("Start " LV_SYMBOL_RIGHT, 180, on_next);
    ui_focus_set(go);
}

static void on_pick_volume(lv_event_t *ev)
{
    const char *vol = lv_event_get_user_data(ev);
    use_volume(vol);
    s_vol_auto = false;
    show(ST_TZ);
}

static void build_storage(void)
{
    static char vols[1 + LX_USBDISK_MAX_DEVICES][8];
    int n = volumes(vols, 1 + LX_USBDISK_MAX_DEVICES);
    s_usb_gen = lx_usbdisk_generation();
    s_sd_seen = bsp_sdcard_mounted();
    if (n == 1) {                       /* nothing to ask */
        use_volume(vols[0]);
        s_vol_auto = true;
        show(ST_TZ);
        return;
    }
    if (n == 0) {
        title("Storage", "Insert an SD card or a USB drive. Apps, games and settings are kept there.");
        lv_obj_t *sp = lv_spinner_create(s_scr);
        lv_obj_set_size(sp, 64, 64);
        lv_obj_align(sp, LV_ALIGN_CENTER, 0, 10);
        text(300 + ui_dy() / 2, &lv_font_montserrat_16, C_DIM,
             "Waiting for a card or a drive. A card already in the board that is not seen may need formatting "
             "(FAT32 or exFAT) on a PC.");
        lv_obj_t *b = button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
        button_right("Skip setup", 180, on_skip);
        ui_focus_set(b);
        return;
    }
    title("Storage", "Where should apps go? Their games and settings go there too.");
    lv_obj_t *first = NULL;
    for (int i = 0; i < n; i++) {
        char desc[72], buf[80];
        vol_desc(vols[i], desc, sizeof(desc));
        snprintf(buf, sizeof(buf), "%s %s", !strcmp(vols[i], "/sd") ? LV_SYMBOL_SD_CARD : LV_SYMBOL_USB, desc);
        lv_obj_t *b = ui_button(s_scr, 24, 140 + i * 64, 560, buf, on_pick_volume);
        lv_obj_remove_event_cb(b, on_pick_volume);
        lv_obj_add_event_cb(b, on_pick_volume, LV_EVENT_CLICKED, vols[i]);
        ui_focus_add(b);
        if (!first) first = b;
    }
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    ui_focus_set(first);
}

static void on_tz(lv_event_t *ev)
{
    lx_net_tz_set(lv_dropdown_get_selected(s_tz));
}

static void build_tz(void)
{
    title("Time zone", "Where are you? The clock follows the zone, summer time included.");
    if (s_folder_note[0]) text(380 + ui_dy(), &lv_font_montserrat_16, C_GREEN, s_folder_note);
    lv_obj_t *z = ui_label(s_scr, &lv_font_montserrat_20, C_TEXT, "Time zone");
    lv_obj_set_pos(z, 24, 162);
    s_tz = lv_dropdown_create(s_scr);
    lv_obj_set_pos(s_tz, 150, 150);
    lv_obj_set_width(s_tz, 320);
    lv_dropdown_clear_options(s_tz);
    for (int i = 0; i < lx_net_tz_count(); i++)
        lv_dropdown_add_option(s_tz, lx_net_tz_name(i), LV_DROPDOWN_POS_LAST);
    lv_dropdown_set_selected(s_tz, lx_net_tz_get());
    lv_obj_set_style_outline_width(s_tz, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_tz, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(s_tz, on_tz, LV_EVENT_VALUE_CHANGED, NULL);
    text(214, &lv_font_montserrat_16, C_DIM, "Gamepad or keys: left / right change it, A goes on. Touch: tap the box.");
    ui_focus_add(s_tz);
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    s_next = button_right("Next " LV_SYMBOL_RIGHT, 160, on_next);
    ui_focus_set(s_tz);
}

static bool cable(char *ip, size_t len)
{
    bsp_ethernet_info_t e;
    if (!bsp_ethernet_info(&e)) return false;
    snprintf(ip, len, "%s", e.ip);
    return true;
}

static bool online(void)
{
    char ip[16];
    return cable(ip, sizeof(ip)) || lx_net_state() == LX_NET_CONNECTED;
}

static void on_scan(lv_event_t *ev)
{
    s_scanning = true;
    if (s_net_rows) lv_obj_clean(s_net_rows);
    lx_net_scan();
}

static void on_other(lv_event_t *ev)
{
    s_net_list = true;
    show(ST_NET);
    on_scan(NULL);
}

static void pw_done(const char *pw)
{
    if (pw) {
        s_joining = true;
        lx_net_connect(s_pick, pw);
        ESP_LOGI(TAG, "joining %s", s_pick);
    }
    show(ST_NET);
}

static void on_net_pick(lv_event_t *ev)
{
    int i = (int)(intptr_t)lv_event_get_user_data(ev);
    snprintf(s_pick, sizeof(s_pick), "%s", s_aps[i].ssid);
    if (!s_aps[i].secure) {
        s_joining = true;
        lx_net_connect(s_pick, "");
        show(ST_NET);
        return;
    }
    char t[64];
    snprintf(t, sizeof(t), "Password for %s", s_pick);
    ui_ask_text(t, true, 63, pw_done);
}

static void net_status(void)
{
    char buf[96];
    switch (lx_net_state()) {
    case LX_NET_CONNECTED:
        snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " Connected to %s, %s", lx_net_ssid(), lx_net_ip()); break;
    case LX_NET_CONNECTING: snprintf(buf, sizeof(buf), "Connecting to %s...", lx_net_ssid()); break;
    case LX_NET_SCANNING: snprintf(buf, sizeof(buf), "Looking for networks..."); break;
    case LX_NET_FAILED:
        snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Could not join %s. Check the password.", lx_net_ssid()); break;
    case LX_NET_NO_RADIO: snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " The Wi-Fi chip did not answer."); break;
    case LX_NET_IDLE: snprintf(buf, sizeof(buf), "Pick your network."); break;
    default: snprintf(buf, sizeof(buf), "Starting the radio..."); break;
    }
    lv_label_set_text(s_net_status, buf);
    s_net_shown = lx_net_state();
}

static void build_net(void)
{
    char ip[16], buf[128];
    title("Network", NULL);
    s_net_rows = NULL;
    lv_obj_t *back = button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    if (cable(ip, sizeof(ip))) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Connected by cable, address %s.", ip);
        text(110, &lv_font_montserrat_24, C_GREEN, buf);
        text(160, &lv_font_montserrat_20, C_DIM, "Nothing to set up here: the Store and the clock use the cable.");
        ui_focus_set(button_right("Next " LV_SYMBOL_RIGHT, 160, on_next));
        s_net_shown = lx_net_state();   /* the tick shows the step again when the cable goes */
        return;
    }
    if (!lx_net_has_wifi()) {           /* Ethernet only: wait for a cable, or skip */
        text(110, &lv_font_montserrat_24, C_TEXT, "Plug in an Ethernet cable.");
        text(160, &lv_font_montserrat_20, C_DIM, "This board has no Wi-Fi. The cable brings the Store, updates and the "
                                                 "time. No network? Skip it.");
        ui_focus_set(button_right("Skip: no network", 230, on_next));
        s_net_shown = lx_net_state();   /* the tick shows the step again when the cable comes */
        return;
    }
    if (lx_net_state() == LX_NET_CONNECTED && !s_net_list) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " Connected to %s, address %s.", lx_net_ssid(), lx_net_ip());
        text(110, &lv_font_montserrat_24, C_GREEN, buf);
        text(160, &lv_font_montserrat_20, C_DIM, "The board joins this network at every start.");
        lv_obj_t *next = button_right("Next " LV_SYMBOL_RIGHT, 160, on_next);
        button_right("Other network", 200, on_other);
        ui_focus_set(next);
        s_net_shown = LX_NET_CONNECTED;
        return;
    }
    text(72, &lv_font_montserrat_20, C_DIM, "Wi-Fi brings the Store, updates and the time. No network? Skip it.");
    s_net_status = ui_label(s_scr, &lv_font_montserrat_16, C_ACCENT, "");
    lv_obj_set_pos(s_net_status, 24, 112);
    s_net_rows = lv_list_create(s_scr);
    lv_obj_set_pos(s_net_rows, 24, 140);
    lv_obj_set_size(s_net_rows, 752 + ui_dx(), 256 + ui_dy());
    lv_obj_set_style_bg_color(s_net_rows, C_PANEL, 0);
    lv_obj_set_style_border_color(s_net_rows, C_BORDER, 0);
    button_left(LV_SYMBOL_REFRESH " Scan", 140, on_scan);
    lv_obj_t *skip = lx_net_state() == LX_NET_CONNECTED ? button_right("Next " LV_SYMBOL_RIGHT, 160, on_next) :
                     button_right("Skip: no network", 230, on_next);
    net_status();
    ui_focus_set(lx_net_state() == LX_NET_NO_RADIO ? skip : back);
    if (!s_scanning) on_scan(NULL);
}

static void net_rows(void)
{
    int n = lx_net_scan_results(s_aps, LX_NET_MAX_APS);
    if (n < 0) return;
    s_scanning = false;
    lv_obj_clean(s_net_rows);
    lv_obj_t *keep = ui_focus_get();
    ui_focus_drop();                    /* before clear: clear forgets the item, its ring would stay */
    ui_focus_clear();
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_scr); i++) {    /* the bottom buttons */
        lv_obj_t *c = lv_obj_get_child(s_scr, i);
        if (lv_obj_check_type(c, &lv_button_class)) ui_focus_add(c);
    }
    lv_obj_t *first = NULL;
    for (int i = 0; i < n; i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s  (%d dBm%s)", s_aps[i].ssid, s_aps[i].rssi,
                 s_aps[i].secure ? ", password" : ", open");
        lv_obj_t *b = lv_list_add_button(s_net_rows, LV_SYMBOL_WIFI, buf);
        lv_obj_set_style_outline_width(b, 3, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_color(b, C_ACCENT, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_pad(b, -3, LV_STATE_FOCUSED);
        lv_obj_set_style_bg_color(b, C_BLUE, LV_STATE_FOCUSED);       /* white rows: the ring alone was faint */
        lv_obj_set_style_text_color(b, C_TEXT, LV_STATE_FOCUSED);
        lv_obj_add_event_cb(b, on_net_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        ui_focus_add(b);
        if (!first) first = b;
    }
    if (!n) lv_list_add_text(s_net_rows, "No networks found. Scan again, or skip.");
    ui_focus_set(first && (lx_net_state() != LX_NET_CONNECTED || s_net_list) ? first : keep);
}

static void clock_show(void)
{
    time_t now = time(NULL);
    char buf[64];
    if (now < 1704067200) {
        snprintf(buf, sizeof(buf), "Not set");
    } else {
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(buf, sizeof(buf), "%a %d %b %Y, %H:%M", &tm);
    }
    lv_label_set_text(s_clock_now, buf);
}

static void clock_closed(bool saved)
{
    s_clock_saved |= saved;
    s_sync_since = 0;
    show(ST_CLOCK);
}

static void on_by_hand(lv_event_t *ev)
{
    s_sync_since = 0;
    if (!ui_clock_open(clock_closed)) lv_label_set_text(s_clock_note, "This board has no clock screen.");
}

static void build_clock(void)
{
    title("Clock", NULL);
    s_clock_now = text(110, &lv_font_montserrat_48, C_TEXT, "");
    s_clock_note = text(190, &lv_font_montserrat_20, C_DIM, "");
    clock_show();
    lv_obj_t *back = button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    lv_obj_t *next = button_right("Next " LV_SYMBOL_RIGHT, 160, on_next);
    lv_obj_t *hand = button_right("Set by hand", 180, on_by_hand);
    bool rtc = bsp_info()->caps & BSP_CAP_RTC;
    if (s_clock_saved) {
        lv_label_set_text(s_clock_note, rtc ? LV_SYMBOL_OK " Saved. The board keeps it when switched off." :
                          LV_SYMBOL_OK " Set. This board has no clock chip: it is lost when switched off, "
                          "and the network sets it again at the next start.");
        ui_focus_set(next);
    } else if (online()) {
        s_sync_base = lx_net_time_syncs();
        s_sync_since = esp_timer_get_time();
        lx_net_time_sync();
        lv_label_set_text(s_clock_note, "Getting the time from the internet...");
        ui_focus_set(next);
    } else {
        lv_label_set_text(s_clock_note, rtc ? "No network: set the date and time by hand." :
                          "No network: set the date and time by hand. This board has no clock chip, so it is "
                          "lost when switched off until the network sets it.");
        ui_focus_set(hand);
    }
    (void)back;
}

static void clock_wait(void)
{
    clock_show();
    if (!s_sync_since) return;
    if (lx_net_time_syncs() != s_sync_base) {
        s_sync_since = 0;
        lv_label_set_text(s_clock_note, LV_SYMBOL_OK " Set from the internet.");
        ESP_LOGI(TAG, "clock from NTP");
    } else if (esp_timer_get_time() - s_sync_since > SYNC_WAIT_US) {
        s_sync_since = 0;
        lv_label_set_text(s_clock_note, LV_SYMBOL_WARNING " The internet did not give the time. Check it, or set it by hand.");
        ESP_LOGW(TAG, "no NTP answer in %d s", SYNC_WAIT_US / 1000000);
    }
}

/* â”€â”€ Launcher update â”€â”€ */

static void on_upd_install(lv_event_t *ev)
{
    char p[48];
    snprintf(p, sizeof(p), "%s/" RESUME_FILE, s_vol);
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "step=choose\n");
        fclose(f);
    }
    ESP_LOGI(TAG, "installing launcher %s; setup goes on after the restart", lx_update_online_version());
    home_update_online();
}

static void build_update(void)
{
    title("Launcher update", NULL);
    s_upd_note = text(110, &lv_font_montserrat_20, C_DIM, "Looking for a newer launcher...");
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    s_upd_skip = button_right("Skip " LV_SYMBOL_RIGHT, 160, on_next);
    ui_focus_set(s_upd_skip);
    s_upd_phase = 0;
}

static void update_wait(void)
{
    lx_online_state_t st = lx_update_online_state();
    if (s_upd_phase == 0) {
        if (st != LX_ONLINE_IDLE) return;           /* the home screen's quiet check is still running */
        s_upd_phase = 1;
        lx_update_online_check();
        return;
    }
    if (s_upd_phase != 1 || st == LX_ONLINE_BUSY || st == LX_ONLINE_IDLE) return;
    s_upd_phase = 2;
    char buf[200], ver[24];
    snprintf(ver, sizeof(ver), "%s", lx_update_online_version());
    lx_update_online_reset();
    if (st == LX_ONLINE_AVAILABLE) {
        ESP_LOGI(TAG, "launcher %s is out", ver);
        snprintf(buf, sizeof(buf), "Launcher %s is out; this board has %s. Install it first? Apps may need it.\n"
                 "The board restarts, and setup goes on where it was.", ver, LX_LAUNCHER_VERSION);
        lv_label_set_text(s_upd_note, buf);
        lv_obj_set_style_text_color(s_upd_note, C_TEXT, 0);
        ui_focus_drop();
        ui_focus_clear();
        lv_obj_delete(s_upd_skip);                  /* "Not now" says it */
        s_upd_skip = NULL;
        s_right_x = 776 + ui_dx();
        for (uint32_t i = 0; i < lv_obj_get_child_count(s_scr); i++)    /* Back */
            if (lv_obj_check_type(lv_obj_get_child(s_scr, i), &lv_button_class)) ui_focus_add(lv_obj_get_child(s_scr, i));
        lv_obj_t *later = button_left("Not now", 160, on_next);
        lv_obj_t *go = button_right(LV_SYMBOL_DOWNLOAD " Install", 180, on_upd_install);
        (void)later;
        ui_focus_set(go);
        return;
    }
    if (st == LX_ONLINE_FAILED) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Could not check: %s", lx_update_online_error());
        lv_label_set_text(s_upd_note, buf);
        return;
    }
    ESP_LOGI(TAG, "launcher %s is the latest", LX_LAUNCHER_VERSION);
    s_upd_auto = true;                              /* nothing to ask */
    show(ST_CHOOSE);
}

/* â”€â”€ Choose â”€â”€ */

static void choose_total(void)
{
    uint64_t need = 0;
    int n = 0;
    for (int i = 0; i < s_nent; i++)
        if (!s_ent[i].have && s_tick[s_ent[i].group]) { need += s_ent[i].bytes; n++; }
    uint64_t free_b = vol_free_bytes(s_vol);
    char a[16], b[16], buf[96];
    size_text(need, a, sizeof(a));
    size_text(free_b, b, sizeof(b));
    snprintf(buf, sizeof(buf), "%d to install, %s.  The %s has %s free.", n, a, vol_name(s_vol), b);
    lv_label_set_text(s_total, buf);
    bool fits = need + 16000000 < free_b;
    lv_obj_set_style_text_color(s_total, fits ? C_DIM : C_RED, 0);
    lv_label_set_text_fmt(lv_obj_get_child(s_install_btn, 0), n ? LV_SYMBOL_DOWNLOAD " Install %d" : "Nothing chosen", n);
    if (fits && n) lv_obj_remove_state(s_install_btn, LV_STATE_DISABLED);
    else lv_obj_add_state(s_install_btn, LV_STATE_DISABLED);
}

static void group_show(int g)
{
    lv_label_set_text(s_grp_box[g], s_tick[g] ? LV_SYMBOL_OK : "");
    lv_obj_set_style_bg_color(s_grp_box[g], s_tick[g] ? C_BLUE : C_PANEL, 0);
}

static void on_group(lv_event_t *ev)
{
    int g = (int)(intptr_t)lv_event_get_user_data(ev);
    s_tick[g] = !s_tick[g];
    if (g == STORE_G_GAMES && s_grp_row[STORE_G_DATA]) {         /* the games' free data goes with them */
        s_tick[STORE_G_DATA] = s_tick[g];
        group_show(STORE_G_DATA);
    }
    group_show(g);
    choose_total();
}

static void on_install(lv_event_t *ev);
static void on_fetch_again(lv_event_t *ev) { store_fetch_now(); show(ST_CHOOSE); }

static void build_choose(void)
{
    title("Apps", NULL);
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    if (time(NULL) < 1704067200) {
        text(110, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_WARNING " Set the clock first: downloads check the date.");
        ui_focus_set(button_right("Skip " LV_SYMBOL_RIGHT, 160, on_next));
        return;
    }
    int cat = store_catalogue_status();
    if (cat == STORE_CAT_NONE) store_fetch_now();
    if (cat != STORE_CAT_READY) {
        bool failed = cat == STORE_CAT_FAILED;
        text(110, &lv_font_montserrat_20, failed ? C_ORANGE : C_DIM, failed ?
             LV_SYMBOL_WARNING " The app list could not be read." : "Reading the app list...");
        if (failed) ui_focus_set(button_right(LV_SYMBOL_REFRESH " Try again", 180, on_fetch_again));
        lv_obj_t *skip = button_right("Skip " LV_SYMBOL_RIGHT, 160, on_next);
        if (!failed) ui_focus_set(skip);
        return;
    }
    if (!s_ent) s_ent = heap_caps_calloc(ENT_MAX, sizeof(store_entry_t), MALLOC_CAP_SPIRAM);
    if (!s_ent) return;
    s_nent = store_entries(s_ent, ENT_MAX);
    text(66, &lv_font_montserrat_20, C_DIM, "Pick what to get now; the Store has the rest any time.");
    lv_obj_t *box = lv_obj_create(s_scr);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 16, 100);
    lv_obj_set_size(box, 768 + ui_dx(), 262 + ui_dy());
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(box, 8, 0);
    lv_obj_set_style_pad_row(box, 8, 0);
    lv_obj_t *first = NULL;
    for (int g = 0; g < STORE_G_N; g++) {
        s_grp_row[g] = NULL;
        int n = 0, have = 0;
        long bytes = 0;
        char names[200] = "";
        for (int i = 0; i < s_nent; i++) {
            if (s_ent[i].group != g) continue;
            n++;
            if (s_ent[i].have) { have++; continue; }
            bytes += s_ent[i].bytes;
            size_t l = strlen(names);
            if (l < sizeof(names) - 4) snprintf(names + l, sizeof(names) - l, "%s%s", l ? ", " : "", s_ent[i].name);
        }
        if (!n) continue;
        lv_obj_t *row = ui_panel(box, 0, 0, 752 + ui_dx(), 64, 12);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *cb = s_grp_box[g] = ui_label(row, &lv_font_montserrat_20, C_TEXT, "");
        lv_obj_set_size(cb, 30, 30);
        lv_obj_set_style_text_align(cb, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_bg_opa(cb, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cb, 2, 0);
        lv_obj_set_style_border_color(cb, C_ACCENT, 0);
        lv_obj_set_style_radius(cb, 6, 0);
        lv_obj_set_style_pad_top(cb, 4, 0);
        lv_obj_align(cb, LV_ALIGN_LEFT_MID, 12, 0);
        char sz[16], head[96];
        size_text(bytes, sz, sizeof(sz));
        const char *what = g == STORE_G_DATA ? "pack" : "app";
        int get = n - have;
        if (have == n) snprintf(head, sizeof(head), "%s   all %d installed", k_group[g], n);
        else snprintf(head, sizeof(head), "%s   %d %s%s, %s", k_group[g], get, what, get == 1 ? "" : "s", sz);
        if (have && have < n) snprintf(head + strlen(head), sizeof(head) - strlen(head), "   (%d installed)", have);
        lv_obj_t *h = ui_label(row, &lv_font_montserrat_20, C_TEXT, head);
        lv_obj_set_pos(h, 58, 6);
        lv_obj_t *d = ui_label(row, &lv_font_montserrat_14, C_DIM, g == STORE_G_COMMUNITY && names[0] ?
                               "Shared by other people, not reviewed by the project" : names);
        lv_label_set_long_mode(d, LV_LABEL_LONG_DOT);
        lv_obj_set_size(d, 680 + ui_dx(), lv_font_get_line_height(&lv_font_montserrat_14));   /* one line, "..." */
        lv_obj_set_pos(d, 58, 36);
        if (have == n) {
            s_tick[g] = false;
            lv_obj_set_style_border_color(cb, C_BORDER, 0);
        } else {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            ui_focus_style(row, 12);
            lv_obj_add_event_cb(row, on_group, LV_EVENT_CLICKED, (void *)(intptr_t)g);
            ui_focus_add(row);
            if (!first) first = row;
        }
        s_grp_row[g] = row;
        group_show(g);
    }
    s_total = text(372 + ui_dy(), &lv_font_montserrat_16, C_DIM, "");
    button_left("Skip", 120, on_next);
    s_install_btn = button_right("", 220, on_install);
    lv_obj_set_style_bg_color(s_install_btn, C_PANEL, LV_STATE_DISABLED);
    choose_total();
    ui_focus_set(lv_obj_has_state(s_install_btn, LV_STATE_DISABLED) && first ? first : s_install_btn);
}

/* â”€â”€ Install â”€â”€ */

static void on_inst_cancel(lv_event_t *ev) { store_queue_cancel(); }
static void on_inst_retry(lv_event_t *ev);

static void install_queue(bool failed_only)
{
    int added = 0;
    for (int i = 0; i < s_ninst; i++) {
        if (failed_only && store_queue_state(s_inst_id[i], NULL) != STORE_Q_FAILED) continue;
        if (store_queue_add(s_inst_id[i])) added++;
        s_inst_seen[i] = 0xFF;
    }
    s_inst_end = false;
    ESP_LOGI(TAG, "%d queued", added);
}

static void build_install(void)
{
    title("Installing", NULL);
    s_inst_sum = text(66, &lv_font_montserrat_20, C_DIM, "");
    lv_obj_t *box = lv_obj_create(s_scr);
    lv_obj_set_pos(box, 24, 100);
    lv_obj_set_size(box, 752 + ui_dx(), 292 + ui_dy());
    lv_obj_set_style_bg_color(box, C_PANEL, 0);
    lv_obj_set_style_border_color(box, C_BORDER, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 4, 0);
    for (int i = 0; i < s_ninst; i++) {
        s_inst_label[i] = ui_label(box, &lv_font_montserrat_16, C_TEXT, "");
        s_inst_seen[i] = 0xFF;
    }
    ui_focus_set(button_right("Cancel", 160, on_inst_cancel));
    s_inst_end = false;
}

static void on_install(lv_event_t *ev)
{
    if (!s_inst_id) {
        s_inst_id = heap_caps_calloc(ENT_MAX, 32, MALLOC_CAP_SPIRAM);
        s_inst_seen = heap_caps_calloc(ENT_MAX, 1, MALLOC_CAP_SPIRAM);
        s_inst_label = heap_caps_calloc(ENT_MAX, sizeof(lv_obj_t *), MALLOC_CAP_SPIRAM);
        if (!s_inst_id || !s_inst_seen || !s_inst_label) return;
    }
    s_ninst = 0;
    for (int i = 0; i < s_nent && s_ninst < ENT_MAX; i++)
        if (!s_ent[i].have && s_tick[s_ent[i].group]) snprintf(s_inst_id[s_ninst++], 32, "%s", s_ent[i].id);
    show(ST_INSTALL);
    install_queue(false);
}

static void on_inst_retry(lv_event_t *ev)
{
    show(ST_INSTALL);
    install_queue(true);
}

static const char *ent_name(const char *id)
{
    for (int i = 0; i < s_nent; i++) if (!strcmp(s_ent[i].id, id)) return s_ent[i].name;
    return id;
}

static void install_watch(void)
{
    int done = 0, failed = 0, left = 0;
    for (int i = 0; i < s_ninst; i++) {
        int pct = 0;
        store_q_t q = store_queue_state(s_inst_id[i], &pct);
        done += q == STORE_Q_DONE;
        failed += q == STORE_Q_FAILED;
        left += q == STORE_Q_WAITING || q == STORE_Q_DOING;
        uint8_t key = q == STORE_Q_DOING ? (uint8_t)(10 + pct) : (uint8_t)q;
        if (key == s_inst_seen[i]) continue;
        s_inst_seen[i] = key;
        char buf[80];
        const char *n = ent_name(s_inst_id[i]);
        lv_color_t c = C_TEXT;
        switch (q) {
        case STORE_Q_WAITING: snprintf(buf, sizeof(buf), "%s   waiting", n); c = C_DIM; break;
        case STORE_Q_DOING:   snprintf(buf, sizeof(buf), LV_SYMBOL_DOWNLOAD "  %s   %d%%", n, pct); c = C_ACCENT; break;
        case STORE_Q_DONE:    snprintf(buf, sizeof(buf), LV_SYMBOL_OK "  %s", n); c = C_GREEN; break;
        case STORE_Q_FAILED:  snprintf(buf, sizeof(buf), LV_SYMBOL_CLOSE "  %s   failed", n); c = C_RED; break;
        default:              snprintf(buf, sizeof(buf), "%s   not installed", n); c = C_DIM; break;
        }
        lv_label_set_text(s_inst_label[i], buf);
        lv_obj_set_style_text_color(s_inst_label[i], c, 0);
        if (q == STORE_Q_DOING) lv_obj_scroll_to_view(s_inst_label[i], LV_ANIM_ON);
    }
    char sum[96];
    if (failed) snprintf(sum, sizeof(sum), "%d of %d installed, %d failed", done, s_ninst, failed);
    else snprintf(sum, sizeof(sum), "%d of %d installed", done, s_ninst);
    int icons = store_fetch_percent();
    if (icons >= 0 && left)                         /* the catalogue read is still saving the icons */
        snprintf(sum + strlen(sum), sizeof(sum) - strlen(sum), ".  Getting the app icons first... %d%%", icons);
    lv_label_set_text(s_inst_sum, sum);
    if (left || store_queue_busy() || s_inst_end) return;
    s_inst_end = true;                              /* all through: Next (and Try again) */
    s_inst_ok = done;
    s_inst_failed = failed;
    ESP_LOGI(TAG, "install: %d done, %d failed, %d not installed", done, failed, s_ninst - done - failed);
    lv_obj_t *old = ui_focus_get();
    ui_focus_drop();
    ui_focus_clear();
    if (old) lv_obj_delete(old);                    /* Cancel */
    s_left_x = 24;
    s_right_x = 776 + ui_dx();
    lv_obj_t *next = button_right("Next " LV_SYMBOL_RIGHT, 160, on_next);
    if (failed) button_right(LV_SYMBOL_REFRESH " Try again", 180, on_inst_retry);
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    ui_focus_set(next);
}

static void build_done(void)
{
    title("All set", NULL);
    char where[24], buf[640];
    static char s_done_line[96];
    snprintf(s_done_line, sizeof(s_done_line), LV_SYMBOL_OK "  %d installed%s.\n", s_inst_ok,
             s_inst_failed ? "; the Store can try the others again" : "");
    snprintf(where, sizeof(where), "%s", s_vol[0] ? vol_name(s_vol) : "card");
    snprintf(buf, sizeof(buf),
             "%s"
             LV_SYMBOL_RIGHT "  Apps, emulators and games: the Store, the first tile on the home screen.\n"
             LV_SYMBOL_RIGHT "  Your ROMs go in roms/<system> on the %s, for example roms/nes: the folders are there.\n"
             LV_SYMBOL_RIGHT "  Copy files from a PC: Settings, %s, File manager.\n"
             LV_SYMBOL_RIGHT "  In an emulator, X or the left edge of the screen opens its menu.\n"
             LV_SYMBOL_RIGHT "  Settings, Run setup goes through this again.",
             !online() ? (lx_net_has_wifi() ? LV_SYMBOL_WARNING "  No network yet: connect in Settings, Wi-Fi, then open the Store.\n" :
                                              LV_SYMBOL_WARNING "  No network yet: plug in an Ethernet cable, then open the Store.\n") :
             s_inst_ok ? s_done_line : "",
             where, lx_net_has_wifi() ? "Wi-Fi" : "Network");
    lv_obj_t *l = text(80, &lv_font_montserrat_20, C_TEXT, buf);
    lv_obj_set_style_text_line_space(l, 12, 0);
    button_left(LV_SYMBOL_LEFT " Back", 140, on_back);
    ui_focus_set(button_right("Finish " LV_SYMBOL_OK, 180, on_finish));
}

static void show(int step)
{
    lv_obj_t *old = s_scr;
    ui_focus_drop();
    ui_focus_clear();
    s_step = step;
    s_scr = ui_screen();
    s_left_x = 24;
    s_right_x = 776 + ui_dx();
    s_tz = s_next = NULL;
    s_net_status = s_net_rows = NULL;
    s_clock_now = s_clock_note = NULL;
    s_upd_note = s_total = s_install_btn = s_inst_sum = NULL;
    for (int g = 0; g < STORE_G_N; g++) s_grp_row[g] = s_grp_box[g] = NULL;
    if (step != ST_NET) s_net_list = s_joining = false;
    if (step != ST_CLOCK) s_sync_since = 0;
    lv_screen_load(s_scr);
    if (old) lv_obj_delete(old);
    switch (step) {
    case ST_WELCOME: build_welcome(); break;
    case ST_STORAGE: build_storage(); break;
    case ST_TZ:      build_tz(); break;
    case ST_NET:     build_net(); break;
    case ST_CLOCK:   build_clock(); break;
    case ST_UPDATE:
        if (!online()) { show(ST_DONE); return; }
        build_update();
        break;
    case ST_CHOOSE:  build_choose(); break;
    case ST_INSTALL: build_install(); break;
    default:         build_done(); break;
    }
}

/* â”€â”€ Home task â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

void setup_tick(void)
{
    if (s_dl_run >= 0) {
        int step = s_dl_run;
        s_dl_run = -1;
        setup_open(step);
    }
    if (s_step < 0 || lv_screen_active() != s_scr) return;      /* closed, or the keyboard / clock screen */
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (now - last < 300000) return;
    last = now;
    if (s_step == ST_STORAGE) {
        if (lx_usbdisk_generation() != s_usb_gen || bsp_sdcard_mounted() != s_sd_seen) show(ST_STORAGE);
        return;
    }
    if (s_step > ST_STORAGE && !vol_mounted(s_vol)) {           /* the card or drive was taken out */
        ESP_LOGW(TAG, "%s gone: back to Storage", s_vol);
        s_vol[0] = 0;
        show(ST_STORAGE);
        return;
    }
    if (s_step == ST_NET) {
        if (s_net_status) {
            if (s_scanning) net_rows();
            if (lx_net_state() != s_net_shown) {
                if (lx_net_state() == LX_NET_CONNECTED && s_joining) {    /* joined: the summary with Next */
                    s_joining = false;
                    s_net_list = false;
                    show(ST_NET);
                    return;
                }
                if (lx_net_state() == LX_NET_FAILED) s_joining = false;
                net_status();
            }
        } else if (lx_net_state() != s_net_shown && (!online() || !lx_net_has_wifi())) {
            show(ST_NET);                       /* lost the network: the list (no Wi-Fi: the cable came or went) */
        }
    } else if (s_step == ST_CLOCK) {
        clock_wait();
    } else if (s_step == ST_UPDATE) {
        update_wait();
    } else if (s_step == ST_CHOOSE && !s_total && store_catalogue_status() != STORE_CAT_READING &&
               time(NULL) >= 1704067200) {
        static int64_t again;
        if (store_catalogue_status() == STORE_CAT_READY || now > again) {   /* the list arrived, or ask again */
            again = now + 5000000;
            if (store_catalogue_status() == STORE_CAT_NONE) store_fetch_now();
            if (store_catalogue_status() == STORE_CAT_READY) show(ST_CHOOSE);
        }
    } else if (s_step == ST_INSTALL) {
        install_watch();
    }
}

bool setup_key(int dx, int dy, int ok, int back)
{
    if (s_step < 0 || lv_screen_active() != s_scr) return false;
    if (back) {
        go_back();
        return true;
    }
    if (s_tz && ui_focus_get() == s_tz) {
        if (dx) {
            int n = lv_dropdown_get_option_count(s_tz);
            lv_dropdown_set_selected(s_tz, (lv_dropdown_get_selected(s_tz) + n + dx) % n);
            on_tz(NULL);
            return true;
        }
        if (ok) {
            on_next(NULL);
            return true;
        }
    }
    return false;
}

/* DevLink (its own task): "" = state, "run [step]" = open */
static void setup_devlink(const char *cmd, char *out, size_t cap)
{
    if (!strncmp(cmd, "run", 3)) {
        int step = 0;
        if (cmd[3] == ' ') sscanf(cmd + 4, "%d", &step);
        if (step < 0 || step >= ST_N) {
            snprintf(out, cap, "setup: steps are 0..%d", ST_N - 1);
            return;
        }
        s_dl_run = step;
        snprintf(out, cap, "setup: opening at %s", k_step_name[step]);
        return;
    }
    if (cmd[0]) {
        snprintf(out, cap, "setup: commands are state | run [step]");
        return;
    }
    int st = s_step;
    snprintf(out, cap, "{\"open\": %s, \"step\": %d, \"name\": \"%s\", \"volume\": \"%s\", \"wanted\": %s}",
             st >= 0 ? "true" : "false", st, st >= 0 ? k_step_name[st] : "", s_vol,
             home_app_count() == 0 ? "true" : "false");
}

bool setup_active(void) { return s_step >= 0; }

void setup_init(void)
{
    lx_devlink_set_setup_hook(setup_devlink);
}
