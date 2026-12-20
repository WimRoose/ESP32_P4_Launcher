/*
 * Launcher home screen (design "Option 2", landscape): header with logo, clock,
 * SD card and settings; the installed apps, the last one run first; a system bar.
 * Plus a settings screen (volume, brightness, system info).
 *
 * LVGL 9 renders the whole 800x480 screen into one PSRAM buffer (direct mode);
 * after each update the compositor rotates it onto the panel. All LVGL calls
 * happen on the home task. While an app runs the task only waits: the app
 * owns the display and input, and the home screen is redrawn when it exits.
 *
 * Apps: /sd/apps or /usb[1-3]/apps/<dir>/<file>.papp, named by their manifest, with an optional
 * icon.png beside the package. Gamepad / keyboard move
 * the focus to the nearest item in the direction pressed; A / Enter starts.
 *
 * Folders: a directory in /sd/apps with no .papp in it, holding app directories
 * (/sd/apps/<folder>/<dir>/<file>.papp), one level only. X / Y, or holding a tile,
 * opens its menu: move an app, rename or delete a folder.
 *
 * The Store (store.c), the first tile of the main page, finds, installs, updates
 * and removes apps; its tile shows how many updates are waiting.
 */
#include "home.h"
#include "usb_storage.h"
#include "esp_attr.h"     /* EXT_RAM_BSS_ATTR */
#include "home_ui.h"
#include "store.h"
#include "setup.h"
#include "bsp.h"
#include "lx_app.h"
#include "lx_audio.h"
#include "lx_comp.h"
#include "lx_common.h"
#include "lx_input.h"
#include "lx_update.h"
#include "lx_appstore.h"
#include "lx_net.h"
#include "lx_bt.h"
#include "lx_c6.h"
#include "lx_web.h"
#include "lx_devlink.h"
#include "lx_usbdisk.h"
#include "esp_system.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "lvgl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "diskio_sdmmc.h"
#include "driver/temperature_sensor.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "home";

/* Paths are capped on purpose; a longer one is cut, not overflowed */
#pragma GCC diagnostic ignored "-Wformat-truncation"

#define LAST_APP_FILE "/sd/launcher/last_app.txt"
#define APPS_STEP     64           /* the table grows by this many entries (apps + folders) */
#define MAX_NAME      24           /* folder name */
#define ICON          88

static const uint32_t TILE_COLORS[] = { 0x2F7BF6, 0x8E44EC, 0x22B35E, 0xF39C12, 0x12A7A7, 0xE8457C, 0x5B4BDB, 0x3B4A63 };

typedef struct {
    char path[160];             /* .papp, or the directory of a folder */
    char icon[176];             /* "S:/sd/apps/x/icon.png" or "" */
    char name[32];
    char id[32];
    char version[16];
    char parent[MAX_NAME + 8];  /* folder it is in, "" = main page */
    bool hidden;                /* PAPP_MF_HIDDEN */
    bool is_folder;
} app_entry_t;

static app_entry_t *s_apps;     /* in PSRAM: internal RAM is short at boot (7" board) */
static int s_napps;             /* entries in s_apps */
static int s_apps_cap;          /* entries allocated; grows by APPS_STEP */
static int s_ninstalled;        /* of them, apps */
static char s_folder[MAX_NAME + 8];     /* folder on screen, "" = main page */
static char s_files_app[160];   /* also opened by the SD card panel */
static char s_last[160];        /* last launched .papp */

static lv_display_t *s_disp;
static uint16_t *s_frame;
static lv_obj_t *s_home, *s_settings;
static lv_obj_t *s_clk_area;            /* home clock: opens the clock setup (every board) */
static void on_clk_open(lv_event_t *ev);
static lv_obj_t *s_clock, *s_date, *s_sd_free, *s_sd_apps, *s_grid, *s_count, *s_title;
static lv_obj_t *s_sd_title;     /* "SD Card (4-bit)"; orange "(1-bit)" = 4-bit failed (D1-D3 contact) */
static lv_obj_t *s_sys_cpu, *s_sys_sram, *s_sys_psram, *s_sys_temp, *s_sys_pads, *s_sys_state;
static lv_obj_t *s_vol_slider, *s_bri_slider, *s_vol_val, *s_bri_val, *s_info;
static lv_obj_t *s_eject_btn;    /* Settings: Eject USB, shown while a drive is mounted */
static lv_obj_t *s_setup_btn;    /* Settings: Run setup (setup.c) */
static void on_setup_click(lv_event_t *ev);
static lv_obj_t *s_usb_storage_btn;
static void on_usb_storage_click(lv_event_t *ev);
static lv_obj_t *s_sd_btn, *s_sd_btn_text, *s_off_btn;   /* Settings: Unmount / Mount SD, Shut down */
static lv_obj_t *s_sd_box, *s_sd_box_text;              /* their dialog */
static volatile bool s_sd_busy;  /* a task mounts / probes the card: the UI leaves /sd alone */
static void on_sdmount_click(lv_event_t *ev);
static void on_off_click(lv_event_t *ev);
static void sd_btn_show(void);
static uint32_t s_web_seen;      /* file manager + DevLink changes already on the grid */
static uint32_t files_changed(void);
static temperature_sensor_handle_t s_tsens;
static char s_launch[160];      /* set by a click; launched by the task loop */
static void *s_launch_image;    /* verified Store download for a one-time PSRAM launch */
static size_t s_launch_image_len;
static int s_volume = 60, s_brightness = 100;
static bool s_show_dev;          /* show PAPP_MF_HIDDEN apps */
static bool s_bat_fitted;        /* BSP_CAP_BATTERY_ASK boards: Settings says a battery is fitted */
static lv_obj_t *s_bat_switch;

/* The battery reading, or -1: none, or a board that can't tell and Settings says there's none */
static int home_battery_mv(void)
{
    uint32_t caps = bsp_info()->caps;
    if (!(caps & BSP_CAP_BATTERY) || ((caps & BSP_CAP_BATTERY_ASK) && !s_bat_fitted)) return -1;
    return bsp_battery_mv();
}
static lv_obj_t *s_dev_switch;
static lv_obj_t *s_auto_btn, *s_auto_val;     /* Settings: the app started at boot */
static void on_auto_click(lv_event_t *ev);
static void autostart_show(void);
static void autostart_load(void);
static void autostart_moved(const char *from_dir, const char *to_dir);

/* ── Focus (gamepad / keyboard): nearest item in the pressed direction ──── */

#define MAX_FOCUS 160            /* the Store: apps + categories + buttons */
static EXT_RAM_BSS_ATTR lv_obj_t *s_focusable[MAX_FOCUS];
static int s_nfocus;
static lv_obj_t *s_focused;

static void focus_clear_list(void)
{
    s_nfocus = 0;
    s_focused = NULL;
}

static void focus_add(lv_obj_t *o)
{
    if (s_nfocus < MAX_FOCUS) s_focusable[s_nfocus++] = o;
}

static void focus_set(lv_obj_t *o)
{
    if (s_focused == o) return;
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    s_focused = o;
    if (o) {
        lv_obj_add_state(o, LV_STATE_FOCUSED);
        if (!lv_obj_get_style_outline_width(o, LV_PART_MAIN)) {    /* message box buttons have no ring of their own */
            lv_obj_set_style_outline_width(o, 3, LV_STATE_FOCUSED);
            lv_obj_set_style_outline_color(o, C_ACCENT, LV_STATE_FOCUSED);
            lv_obj_set_style_outline_pad(o, 3, LV_STATE_FOCUSED);
        }
        lv_obj_scroll_to_view_recursive(o, LV_ANIM_ON);
    }
}

static void focus_move(int dx, int dy)
{
    if (!s_focused) {
        if (s_nfocus) focus_set(s_focusable[0]);
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(s_focused, &a);
    int cx = (a.x1 + a.x2) / 2, cy = (a.y1 + a.y2) / 2;
    lv_obj_t *best = NULL;
    int best_score = 1 << 30;
    for (int i = 0; i < s_nfocus; i++) {
        lv_obj_t *o = s_focusable[i];
        if (o == s_focused) continue;
        lv_area_t b;
        lv_obj_get_coords(o, &b);
        int ox = (b.x1 + b.x2) / 2 - cx, oy = (b.y1 + b.y2) / 2 - cy;
        int along = ox * dx + oy * dy, across = abs(dx ? oy : ox);
        if (along <= 0) continue;
        /* Something in the same row (or column) wins over a nearer one beside it */
        bool inline_ = dx ? b.y1 <= a.y2 && b.y2 >= a.y1 : b.x1 <= a.x2 && b.x2 >= a.x1;
        int score = inline_ ? along : 100000 + along + 3 * across;
        if (score < best_score) { best_score = score; best = o; }
    }
    if (best) focus_set(best);
}

/* ── Apps ──────────────────────────────────────────────────────────────── */

static int app_cmp(const void *a, const void *b)
{
    const app_entry_t *x = a, *y = b;
    if (x->is_folder != y->is_folder) return y->is_folder - x->is_folder;
    return strcasecmp(x->name, y->name);
}

/* Makes room for one more entry; false when PSRAM is out (logged once) */
static bool apps_room(void)
{
    if (s_napps < s_apps_cap) return true;
    app_entry_t *n = heap_caps_realloc(s_apps, (s_apps_cap + APPS_STEP) * sizeof(app_entry_t), MALLOC_CAP_SPIRAM);
    if (!n) {
        ESP_LOGW(TAG, "no memory for more than %d apps and folders", s_apps_cap);
        return false;
    }
    s_apps = n;
    s_apps_cap += APPS_STEP;
    return true;
}

/* Adds the app in dir; false if there is no .papp in it */
static bool scan_app(const char *dir, const char *parent)
{
    bool found = false;
    DIR *sd = opendir(dir);
    if (!sd) return true;
    struct dirent *fe;
    while (apps_room() && (fe = readdir(sd))) {
        size_t n = strlen(fe->d_name);
        if (n < 6 || strcasecmp(fe->d_name + n - 5, ".papp") != 0) continue;
        app_entry_t *e = &s_apps[s_napps];
        memset(e, 0, sizeof(*e));
        snprintf(e->parent, sizeof(e->parent), "%s", parent);
        snprintf(e->path, sizeof(e->path), "%s/%s", dir, fe->d_name);
        papp_manifest_t m;
        if (lx_app_read_manifest(e->path, &m) == ESP_OK) {
            snprintf(e->name, sizeof(e->name), "%s", m.name);
            snprintf(e->id, sizeof(e->id), "%s", m.id);
            snprintf(e->version, sizeof(e->version), "%s", m.version);
            e->hidden = m.flags & PAPP_MF_HIDDEN;
            if (strcmp(m.id, "tool.files") == 0) {
                snprintf(s_files_app, sizeof(s_files_app), "%s", e->path);
            }
        } else {
            snprintf(e->name, sizeof(e->name), "%.*s", (int)(n - 5), fe->d_name);
        }
        char icon[160];
        struct stat st;
        snprintf(icon, sizeof(icon), "%s/icon.png", dir);
        if (stat(icon, &st) == 0) snprintf(e->icon, sizeof(e->icon), "S:%s", icon);
        if (!e->hidden || s_show_dev) {
            s_napps++;
            s_ninstalled++;
        }
        found = true;
        break;                                      /* one app per directory */
    }
    closedir(sd);
    return found;
}

static void scan_dir(const char *base, const char *parent)
{
    DIR *d = opendir(base);
    if (!d) return;
    struct dirent *de;
    while (apps_room() && (de = readdir(d))) {
        if (de->d_name[0] == '.' || de->d_type != DT_DIR) continue;
        char dir[128];
        snprintf(dir, sizeof(dir), "%s/%s", base, de->d_name);
        if (scan_app(dir, parent) || parent[0] || !apps_room()) continue;
        app_entry_t *e = &s_apps[s_napps++];        /* no app in it: a folder */
        memset(e, 0, sizeof(*e));
        e->is_folder = true;
        snprintf(e->path, sizeof(e->path), "%s", dir);
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        char icon[160];                             /* a folder can have its own icon too */
        struct stat st;
        snprintf(icon, sizeof(icon), "%s/icon.png", dir);
        if (stat(icon, &st) == 0) snprintf(e->icon, sizeof(e->icon), "S:%s", icon);
        scan_dir(dir, de->d_name);
    }
    closedir(d);
}

/* The Store's icon, and the Community folder's when a card has that folder (community apps
 * used to be installed there; now they go to their category's folder, so it is no longer
 * made), are built into the launcher and written to the card for LVGL. */
extern const uint8_t folder_community_png_start[] asm("_binary_folder_community_png_start");
extern const uint8_t folder_community_png_end[] asm("_binary_folder_community_png_end");
extern const uint8_t store_png_start[] asm("_binary_store_png_start");
extern const uint8_t store_png_end[] asm("_binary_store_png_end");
#define STORE_ICON "/sd/launcher/store.png"

/* Writes a built-in file unless the card has one (of the same size: keep_any = any size) */
static void embedded_file(const char *path, const uint8_t *start, const uint8_t *end, bool keep_any)
{
    struct stat st;
    if (stat(path, &st) == 0 && (keep_any || st.st_size == end - start)) return;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(start, 1, end - start, f);
    fclose(f);
}

static void community_folder(void)
{
    static bool done;
    struct stat st;
    if (done) return;
    if (stat(APPS_DIR, &st) != 0) return;                   /* no card (yet) */
    done = true;
    mkdir("/sd/launcher", 0775);
    embedded_file(STORE_ICON, store_png_start, store_png_end, false);
    const char *dir = APPS_DIR "/" LX_APPSTORE_COMMUNITY;
    if (stat(dir, &st) != 0) return;
    embedded_file(APPS_DIR "/" LX_APPSTORE_COMMUNITY "/icon.png", folder_community_png_start,
                  folder_community_png_end, true);
}

static void scan_apps(void)
{
    community_folder();
    s_napps = s_ninstalled = 0;
    s_files_app[0] = 0;
    if (!apps_room()) return;
    scan_dir(APPS_DIR, "");
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES && apps_room(); i++) {
        lx_usbdisk_info_t usb;
        lx_usbdisk_info_at(i, &usb);
        if (!usb.mounted) continue;
        char root[16];
        if (i == 0) snprintf(root, sizeof(root), "/usb/apps");
        else snprintf(root, sizeof(root), "/usb%u/apps", i);
        scan_dir(root, "");
    }
    bool here = false;
    for (int i = 0; i < s_napps; i++) here |= s_apps[i].is_folder && strcmp(s_apps[i].name, s_folder) == 0;
    if (!here) s_folder[0] = 0;
    qsort(s_apps, s_napps, sizeof(app_entry_t), app_cmp);

    s_last[0] = 0;
    FILE *f = fopen(LAST_APP_FILE, "r");
    if (f) {
        if (fgets(s_last, sizeof(s_last), f)) s_last[strcspn(s_last, "\r\n")] = 0;
        fclose(f);
    }
    /* The last app run comes first (and gets the focus) */
    for (int i = 1; i < s_napps; i++) {
        if (strcmp(s_apps[i].path, s_last) != 0) continue;
        app_entry_t last = s_apps[i];
        memmove(&s_apps[1], &s_apps[0], i * sizeof(app_entry_t));
        s_apps[0] = last;
        break;
    }
}

static void remember_last(const char *path)
{
    mkdir("/sd/launcher", 0775);
    FILE *f = fopen(LAST_APP_FILE, "w");
    if (f) {
        fprintf(f, "%s\n", path);
        fclose(f);
    }
    snprintf(s_last, sizeof(s_last), "%s", path);
}

/* An icon: the PNG src scaled to size, or a coloured tile with the initial of name
 * (key picks the colour; a folder gets the folder symbol) */
static lv_obj_t *icon_box(lv_obj_t *parent, const char *src, const char *key, const char *name, bool folder, int size)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, size, size);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(box, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_style_radius(box, size / 4, 0);
    lv_obj_set_style_clip_corner(box, true, 0);

    if (src && src[0]) {
        lv_image_header_t h;
        if (lv_image_decoder_get_info(src, &h) == LV_RESULT_OK && h.w && h.h) {
            lv_obj_t *img = lv_image_create(box);
            lv_image_set_src(img, src);
            int big = h.w > h.h ? h.w : h.h;
            lv_image_set_scale(img, (uint32_t)(256 * size / big));
            lv_obj_center(img);
            return box;
        }
    }
    uint32_t hash = 5381;
    for (const char *p = key && key[0] ? key : "?"; *p; p++) hash = hash * 33 + (uint8_t)*p;
    uint32_t c = folder ? 0xD9921A : TILE_COLORS[hash % (sizeof(TILE_COLORS) / sizeof(TILE_COLORS[0]))];
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, lv_color_lighten(lv_color_hex(c), 40), 0);
    lv_obj_set_style_bg_grad_color(box, lv_color_hex(c), 0);
    lv_obj_set_style_bg_grad_dir(box, LV_GRAD_DIR_VER, 0);
    lv_obj_t *l = lv_label_create(box);
    char initial[2] = { name && name[0] ? (char)toupper((unsigned char)name[0]) : '?', 0 };
    lv_label_set_text(l, folder ? LV_SYMBOL_DIRECTORY : initial);
    lv_obj_set_style_text_font(l, size >= 80 ? &lv_font_montserrat_48 : &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(l, C_TEXT, 0);
    lv_obj_center(l);
    return box;
}

static lv_obj_t *make_icon(lv_obj_t *parent, const app_entry_t *e, int size)
{
    return icon_box(parent, e->icon, e->id[0] ? e->id : e->name, e->name, e->is_folder, size);
}

/* The Store's tile: first on the main page, not an app on the card */
static app_entry_t s_store_tile = { .path = "store", .icon = "S:" STORE_ICON, .name = "Store", .id = "launcher.store" };
static lv_obj_t *s_store_badge;         /* updates waiting, on the tile */
static int s_badge_shown;

/* ── Clicks ────────────────────────────────────────────────────────────── */

static bool s_long_press;        /* the click ending a long press is not a click */
static void folder_enter(const char *name);
static void tile_menu(const app_entry_t *e);

static bool s_find_pick;         /* the search screen chooses the app started at boot */
static void autostart_pick(const char *path);

static void on_tile_click(lv_event_t *ev)
{
    const app_entry_t *e = lv_event_get_user_data(ev);
    if (s_long_press) s_long_press = false;
    else if (s_find_pick) autostart_pick(e->path);
    else if (e == &s_store_tile) store_open(NULL);
    else if (e->is_folder) folder_enter(e->name);
    else snprintf(s_launch, sizeof(s_launch), "%s", e->path);
}

static void on_tile_long(lv_event_t *ev)
{
    s_long_press = true;
    tile_menu(lv_event_get_user_data(ev));
}

static void show_settings(void);

static void on_gear_click(lv_event_t *ev)   { show_settings(); }
static void on_back_click(lv_event_t *ev)   { show_home(); }

/* ── Home screen ───────────────────────────────────────────────────────── */

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, text);
    return l;
}

/* The layout is drawn for 800x480; on a bigger screen right-hand items move by
 * s_dx, bottom ones by s_dy, and full-width ones grow by them */
static int s_dx, s_dy;

static lv_obj_t *panel(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(p, radius, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p, C_PANEL, 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_border_color(p, C_BORDER, 0);
    return p;
}

/* Focus look for clickable things: a bright outline */
static void focus_style(lv_obj_t *o, int radius)
{
    lv_obj_set_style_outline_width(o, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(o, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(o, 2, LV_STATE_FOCUSED);
    lv_obj_set_style_radius(o, radius, 0);
}

static void badge_update(void)
{
    s_badge_shown = store_updates();
    if (!s_store_badge) return;
    lv_label_set_text_fmt(s_store_badge, "%d", s_badge_shown);
    if (s_badge_shown) lv_obj_remove_flag(s_store_badge, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_store_badge, LV_OBJ_FLAG_HIDDEN);
}

/* A small red dot at the top-right corner of o (hidden until shown) */
static lv_obj_t *red_dot(lv_obj_t *o, int size)
{
    lv_obj_t *d = lv_obj_create(o);
    lv_obj_remove_style_all(d);
    lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(d, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(d, size, size);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(d, C_RED, 0);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(d, 2, 0);
    lv_obj_set_style_border_color(d, C_BG_TOP, 0);
    /* aligned to the content area: undo the padding to reach the corner */
    lv_obj_align(d, LV_ALIGN_TOP_RIGHT, lv_obj_get_style_pad_right(o, 0) - 3,
                 3 - lv_obj_get_style_pad_top(o, 0));
    return d;
}

/* An app's tile: icon + name; a click starts it (or opens the folder / Store) */
static lv_obj_t *app_tile(lv_obj_t *parent, app_entry_t *e, bool menu)
{
    lv_obj_t *t = lv_obj_create(parent);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, 118, 128);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
    focus_style(t, 18);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_color(t, C_FOCUS, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(t, C_FOCUS, LV_STATE_PRESSED);
    lv_obj_t *ic = make_icon(t, e, ICON);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_t *l = label(t, &lv_font_montserrat_16, C_TEXT, e->name);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, 112);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_obj_set_user_data(t, e);
    lv_obj_add_event_cb(t, on_tile_click, LV_EVENT_CLICKED, e);
    if (menu) lv_obj_add_event_cb(t, on_tile_long, LV_EVENT_LONG_PRESSED, e);
    return t;
}

static void on_setup_click(lv_event_t *ev) { setup_open(0); }
static lv_obj_t *wifi_button(lv_obj_t *parent, int x, int y, int w, const char *text, lv_event_cb_t cb);

static void build_grid(void)
{
    lv_obj_clean(s_grid);
    s_store_badge = NULL;
    int shown = 0;
    for (int i = -1; i < s_napps; i++) {
        app_entry_t *e = i < 0 ? &s_store_tile : &s_apps[i];
        if (i < 0 ? s_folder[0] != 0 : strcmp(e->parent, s_folder) != 0) continue;
        shown += i >= 0;
        lv_obj_t *t = app_tile(s_grid, e, true);
        if (i < 0) {
            s_store_badge = label(t, &lv_font_montserrat_16, C_TEXT, "");
            lv_obj_set_style_bg_opa(s_store_badge, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(s_store_badge, C_RED, 0);
            lv_obj_set_style_radius(s_store_badge, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_min_width(s_store_badge, 26, 0);
            lv_obj_set_style_pad_ver(s_store_badge, 3, 0);
            lv_obj_set_style_pad_hor(s_store_badge, 6, 0);
            lv_obj_set_style_text_align(s_store_badge, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(s_store_badge, LV_ALIGN_TOP_RIGHT, -6, 0);
            badge_update();
        }
    }
    if (!shown) {
        lv_obj_t *l = label(s_grid, &lv_font_montserrat_16, C_DIM, s_folder[0] ?
                            "This folder is empty. To add an app, hold it or press X on the main page." :
                            "No apps on the SD card yet: open the Store to get some.");
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, s_folder[0] ? 700 : 560);
        lv_obj_set_style_pad_top(l, 40, 0);
        if (!s_folder[0]) {             /* the first-start setup: storage, network, clock (setup.c) */
            lv_label_set_text(l, "No apps on the SD card yet: open the Store to get some, or run the setup.");
            lv_obj_t *b = wifi_button(s_grid, 0, 0, 200, LV_SYMBOL_SETTINGS " Set up", on_setup_click);
            lv_obj_set_style_margin_top(b, 40, 0);
        }
    }
    if (s_folder[0]) {
        char buf[48];
        snprintf(buf, sizeof(buf), LV_SYMBOL_DIRECTORY "  %s", s_folder);
        lv_label_set_text(s_title, buf);
        lv_label_set_text(s_count, LV_SYMBOL_LEFT " Back");
    } else {
        lv_label_set_text(s_title, "Applications");
        lv_label_set_text(s_count, LV_SYMBOL_PLUS " New folder");
    }
}

static lv_obj_t *s_gear, *s_sd, *s_find_btn;
static lv_obj_t *s_gear_dot, *s_upd_dot;      /* a launcher update is waiting */

static void home_focus_list(void)
{
    lv_obj_t *keep = s_focused;
    focus_clear_list();
    lv_obj_remove_state(s_gear, LV_STATE_FOCUSED);      /* s_focused may have been reset */
    lv_obj_remove_state(s_count, LV_STATE_FOCUSED);
    lv_obj_remove_state(s_sd, LV_STATE_FOCUSED);
    lv_obj_remove_state(s_find_btn, LV_STATE_FOCUSED);
    if (s_clk_area) lv_obj_remove_state(s_clk_area, LV_STATE_FOCUSED);
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_grid); i++) {
        lv_obj_t *c = lv_obj_get_child(s_grid, i);
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_CLICKABLE)) focus_add(c);
    }
    focus_add(s_gear);
    focus_add(s_sd);
    focus_add(s_count);
    focus_add(s_find_btn);
    if (s_clk_area) focus_add(s_clk_area);
    bool still_there = false;
    for (int i = 0; i < s_nfocus; i++) still_there |= s_focusable[i] == keep;
    s_focused = NULL;
    lv_obj_t *first = s_nfocus ? s_focusable[0] : NULL;
    if (first && lv_obj_get_user_data(first) == &s_store_tile && s_nfocus > 1 &&
        lv_obj_get_parent(s_focusable[1]) == s_grid)
        first = s_focusable[1];                         /* the last app run, ready to start again */
    focus_set(still_there ? keep : first);
    if (!still_there) lv_obj_scroll_to_y(s_grid, 0, LV_ANIM_OFF);
}

/* Redraws the grid and puts the focus on the entry with this path */
static void home_show(const char *focus)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    s_focused = NULL;
    build_grid();
    for (uint32_t i = 0; focus && i < lv_obj_get_child_count(s_grid); i++) {
        lv_obj_t *c = lv_obj_get_child(s_grid, i);
        const app_entry_t *e = lv_obj_get_user_data(c);
        if (e && strcmp(e->path, focus) == 0) s_focused = c;
    }
    home_focus_list();
}

static void home_view(const char *focus)
{
    scan_apps();
    home_show(focus);
}

static void on_count_click(lv_event_t *ev);
static void on_find_click(lv_event_t *ev);
static void on_sd_click(lv_event_t *ev);

static void build_home(void)
{
    s_home = lv_obj_create(NULL);
    lv_obj_remove_flag(s_home, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_home, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_home, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_home, LV_GRAD_DIR_VER, 0);

    /* Header: logo, clock, SD card, settings */
    lv_obj_t *p4 = label(s_home, &lv_font_montserrat_48, C_ACCENT, "P4");
    lv_obj_set_pos(p4, 18, 6);
    lv_obj_t *name = label(s_home, &lv_font_montserrat_48, C_TEXT, "Launcher");
    lv_obj_set_pos(name, 92, 6);
    lv_obj_t *sub = label(s_home, &lv_font_montserrat_16, C_DIM, "ESP32-P4  Application Hub");
    lv_obj_set_pos(sub, 22, 62);

    {                                                   /* the clock opens its setup (time zone: every board) */
        s_clk_area = lv_obj_create(s_home);
        lv_obj_remove_style_all(s_clk_area);
        lv_obj_set_pos(s_clk_area, 340 + s_dx / 2, 4);
        lv_obj_set_size(s_clk_area, 270, 82);
        lv_obj_add_flag(s_clk_area, LV_OBJ_FLAG_CLICKABLE);
        focus_style(s_clk_area, 14);
        lv_obj_set_style_bg_color(s_clk_area, C_FOCUS, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(s_clk_area, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_add_event_cb(s_clk_area, on_clk_open, LV_EVENT_CLICKED, NULL);
    }
    s_clock = label(s_home, &lv_font_montserrat_48, C_TEXT, "--:--");
    lv_obj_set_pos(s_clock, 352 + s_dx / 2, 6);
    s_date = label(s_home, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_date, 356 + s_dx / 2, 62);

    lv_obj_t *sd = s_sd = panel(s_home, 506 + s_dx, 10, 214, 76, 14);
    lv_obj_add_flag(sd, LV_OBJ_FLAG_CLICKABLE);
    focus_style(sd, 14);
    lv_obj_set_style_bg_color(sd, C_FOCUS, LV_STATE_PRESSED);
    lv_obj_add_event_cb(sd, on_sd_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sdi = label(sd, &lv_font_montserrat_28, C_GREEN, LV_SYMBOL_SD_CARD);
    lv_obj_set_pos(sdi, 14, 20);
    s_sd_title = label(sd, &lv_font_montserrat_16, C_TEXT, "SD Card");
    lv_obj_set_pos(s_sd_title, 52, 6);
    s_sd_free = label(sd, &lv_font_montserrat_16, C_GREEN, "");
    lv_obj_set_pos(s_sd_free, 52, 28);
    s_sd_apps = label(sd, &lv_font_montserrat_14, C_DIM, "");
    lv_obj_set_pos(s_sd_apps, 52, 50);

    s_gear = lv_obj_create(s_home);
    lv_obj_remove_style_all(s_gear);
    lv_obj_set_pos(s_gear, 732 + s_dx, 20);
    lv_obj_set_size(s_gear, 56, 56);
    lv_obj_add_flag(s_gear, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(s_gear, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_gear, lv_color_hex(0x16243D), 0);
    lv_obj_set_style_border_width(s_gear, 1, 0);
    lv_obj_set_style_border_color(s_gear, C_BORDER, 0);
    focus_style(s_gear, 14);
    lv_obj_t *gi = label(s_gear, &lv_font_montserrat_28, C_TEXT, LV_SYMBOL_SETTINGS);
    lv_obj_center(gi);
    lv_obj_add_event_cb(s_gear, on_gear_click, LV_EVENT_CLICKED, NULL);
    s_gear_dot = red_dot(s_gear, 16);

    /* Applications */
    s_title = label(s_home, &lv_font_montserrat_20, C_TEXT, "Applications");
    lv_obj_set_pos(s_title, 20, 100);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);    /* a long folder name stops before Search */
    lv_obj_set_width(s_title, 270 + s_dx / 2);

    s_find_btn = lv_obj_create(s_home);                    /* Search: a field-like pill */
    lv_obj_remove_style_all(s_find_btn);
    lv_obj_remove_flag(s_find_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_find_btn, 300 + s_dx / 2, 95);
    lv_obj_set_size(s_find_btn, 200, 30);
    lv_obj_add_flag(s_find_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_find_btn, 4);
    lv_obj_set_style_bg_opa(s_find_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_find_btn, lv_color_hex(0x16243D), 0);
    lv_obj_set_style_bg_color(s_find_btn, C_FOCUS, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_find_btn, 1, 0);
    lv_obj_set_style_border_color(s_find_btn, C_BORDER, 0);
    focus_style(s_find_btn, LV_RADIUS_CIRCLE);
    lv_obj_t *lens = lv_obj_create(s_find_btn);            /* magnifier: a ring and a handle */
    lv_obj_remove_style_all(lens);
    lv_obj_remove_flag(lens, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(lens, 13, 6);
    lv_obj_set_size(lens, 13, 13);
    lv_obj_set_style_radius(lens, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(lens, 2, 0);
    lv_obj_set_style_border_color(lens, C_DIM, 0);
    static const lv_point_precise_t handle[] = { { 0, 0 }, { 5, 5 } };
    lv_obj_t *hl = lv_line_create(s_find_btn);
    lv_line_set_points(hl, handle, 2);
    lv_obj_set_pos(hl, 23, 17);
    lv_obj_set_style_line_width(hl, 3, 0);
    lv_obj_set_style_line_rounded(hl, true, 0);
    lv_obj_set_style_line_color(hl, C_DIM, 0);
    lv_obj_t *ft = label(s_find_btn, &lv_font_montserrat_16, C_DIM, "Search apps");
    lv_obj_set_pos(ft, 40, 5);
    lv_obj_add_event_cb(s_find_btn, on_find_click, LV_EVENT_CLICKED, NULL);
    s_count = label(s_home, &lv_font_montserrat_16, lv_color_hex(0x6F8FC0), "");
    lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -22, 103);
    lv_obj_add_flag(s_count, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_count, 12);
    focus_style(s_count, 6);
    lv_obj_add_event_cb(s_count, on_count_click, LV_EVENT_CLICKED, NULL);

    s_grid = lv_obj_create(s_home);
    lv_obj_remove_style_all(s_grid);
    lv_obj_set_pos(s_grid, 10, 128);
    lv_obj_set_size(s_grid, 780 + s_dx, 292 + s_dy);
    lv_obj_set_flex_flow(s_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_all(s_grid, 6, 0);
    /* Fit all eight 118px touch tiles on 1024px boards without shrinking them. */
    lv_obj_set_style_pad_column(s_grid, 4, 0);
    lv_obj_set_style_pad_row(s_grid, 6, 0);
    lv_obj_set_scroll_dir(s_grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_grid, LV_SCROLLBAR_MODE_ACTIVE);

    /* System bar */
    lv_obj_t *bar = panel(s_home, 16, 426 + s_dy, 768 + s_dx, 46, 12);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    s_sys_cpu = label(bar, &lv_font_montserrat_14, C_TEXT, "");
    s_sys_sram = label(bar, &lv_font_montserrat_14, C_TEXT, "");
    s_sys_psram = label(bar, &lv_font_montserrat_14, C_TEXT, "");
    s_sys_temp = label(bar, &lv_font_montserrat_14, C_TEXT, "");
    s_sys_pads = label(bar, &lv_font_montserrat_14, C_TEXT, "");
    s_sys_state = label(bar, &lv_font_montserrat_14, C_GREEN, LV_SYMBOL_OK " System ready");
}

static void refresh_home(void)
{
    scan_apps();
    build_grid();
    home_focus_list();
}

/* ── Settings screen ───────────────────────────────────────────────────── */

static void save_settings(void)
{
    nvs_handle_t h;
    if (nvs_open("launcher", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "volume", (uint8_t)s_volume);
    nvs_set_u8(h, "bright", (uint8_t)s_brightness);
    nvs_commit(h);
    nvs_close(h);
}

static void apply_settings(void)
{
    lx_audio_master_volume(s_volume);
    bsp_display_backlight(s_brightness);
    char buf[16];
    if (s_vol_val) {
        snprintf(buf, sizeof(buf), "%d%%", s_volume);
        lv_label_set_text(s_vol_val, buf);
        snprintf(buf, sizeof(buf), "%d%%", s_brightness);
        lv_label_set_text(s_bri_val, buf);
    }
}

static void on_slider(lv_event_t *ev)
{
    lv_obj_t *s = lv_event_get_target(ev);
    if (s == s_vol_slider) s_volume = lv_slider_get_value(s);
    else s_brightness = lv_slider_get_value(s);
    apply_settings();
    if (lv_event_get_code(ev) == LV_EVENT_RELEASED) save_settings();
}

static lv_obj_t *settings_row(lv_obj_t *parent, int y, const char *title, const char *symbol,
                              int min, int max, int value, lv_obj_t **val_out)
{
    lv_obj_t *row = panel(parent, 24, y, 752 + s_dx, 64, 14);
    lv_obj_t *ic = label(row, &lv_font_montserrat_24, C_ACCENT, symbol);
    lv_obj_set_pos(ic, 18, 18);
    lv_obj_t *t = label(row, &lv_font_montserrat_20, C_TEXT, title);
    lv_obj_set_pos(t, 60, 20);
    lv_obj_t *s = lv_slider_create(row);
    lv_obj_set_size(s, 420 + s_dx, 12);
    lv_obj_set_pos(s, 220, 26);
    lv_slider_set_range(s, min, max);
    lv_slider_set_value(s, value, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s, C_BLUE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, C_TEXT, LV_PART_KNOB);
    lv_obj_set_style_outline_width(s, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s, 8, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(s, on_slider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s, on_slider, LV_EVENT_RELEASED, NULL);
    *val_out = label(row, &lv_font_montserrat_20, C_DIM, "");
    lv_obj_set_pos(*val_out, 668 + s_dx, 20);
    return s;
}

static lv_obj_t *s_back;
static void refresh_info(void);
static void upd_message(const char *title, const char *text);
static void on_eject_click(lv_event_t *ev);
static void settings_focus_list(void);
static bool upd_box_open(void);
static void show_settings(void);

/* ── Controller mapping ──────────────────────────────────────── */

#define MAP_STEP_US 6000000             /* nothing pressed for this long: skip the step */

static const struct { const char *name; uint8_t bit; } k_map_steps[] = {
    { "D-pad UP", 16 }, { "D-pad DOWN", 17 }, { "D-pad LEFT", 18 }, { "D-pad RIGHT", 19 },
    { "A", 0 }, { "B", 1 }, { "X", 2 }, { "Y", 3 }, { "L1", 4 }, { "R1", 5 }, { "L2", 6 },
    { "R2", 7 }, { "SELECT", 8 }, { "START", 9 }, { "L3", 10 }, { "R3", 11 },
};
#define MAP_STEPS ((int)(sizeof(k_map_steps) / sizeof(k_map_steps[0])))

static lv_obj_t *s_map_btn, *s_map_scr, *s_map_prompt, *s_map_hint, *s_map_bar;
static int s_map_step = -1, s_map_player, s_map_done;
static uint8_t s_map[LX_INPUT_MAP_BITS];
static bool s_map_armed;                /* all released since the last step */
static int64_t s_map_since;

/* The pad's picture (/sd/config/pads/<name>.png, 400x220) and where each function is (<name>.txt:
 * "A=x,y,r" or "L1=x,y,rx,ry", tools/make_pad_pictures.py); the step's button gets a ring */
#define PADS_DIR "/sd/config/pads"
static lv_obj_t *s_map_pic, *s_map_ring;
static EXT_RAM_BSS_ATTR struct { char fn[8]; int16_t x, y, rx, ry; } s_map_pos[24];
static int s_map_npos;

static const char *map_fn_name(int bit)
{
    static const char *const n[LX_INPUT_MAP_BITS] = {
        "A", "B", "X", "Y", "L1", "R1", "L2", "R2", "SELECT", "START", "L3", "R3", "HOME", "", "", "",
        "UP", "DOWN", "LEFT", "RIGHT",
    };
    return bit >= 0 && bit < LX_INPUT_MAP_BITS ? n[bit] : "";
}

static void map_load_picture(void)
{
    char name[24], path[64];
    s_map_npos = 0;
    lv_obj_add_flag(s_map_pic, LV_OBJ_FLAG_HIDDEN);
    if (!lx_input_pad_picture(s_map_player, name, sizeof(name))) return;
    snprintf(path, sizeof(path), "S:" PADS_DIR "/%s.png", name);
    lv_image_header_t h;
    if (lv_image_decoder_get_info(path, &h) != LV_RESULT_OK) {
        ESP_LOGI(TAG, "map: no picture %s", path);
        return;
    }
    lv_image_set_src(s_map_pic, path);
    lv_obj_remove_flag(s_map_pic, LV_OBJ_FLAG_HIDDEN);
    snprintf(path, sizeof(path), PADS_DIR "/%s.txt", name);
    FILE *f = fopen(path, "r");
    char line[64];
    while (f && fgets(line, sizeof(line), f) && s_map_npos < (int)(sizeof(s_map_pos) / sizeof(s_map_pos[0]))) {
        char fn[8];
        int x, y, rx, ry = -1;
        int n = sscanf(line, "%7[A-Z0-9]=%d,%d,%d,%d", fn, &x, &y, &rx, &ry);
        if (n < 4) continue;
        typeof(s_map_pos[0]) *p = &s_map_pos[s_map_npos++];
        snprintf(p->fn, sizeof(p->fn), "%s", fn);
        p->x = x, p->y = y, p->rx = rx, p->ry = n == 5 ? ry : rx;
    }
    if (f) fclose(f);
}

/* the picture moves the prompt below it */
static void map_layout(bool pic)
{
    lv_obj_align(s_map_prompt, LV_ALIGN_CENTER, 0, pic ? 66 : -40);
    lv_obj_align(s_map_hint, LV_ALIGN_CENTER, 0, pic ? 112 : 20);
    lv_obj_align(s_map_bar, LV_ALIGN_CENTER, 0, pic ? 134 : 70);
}

static void map_ring(int bit)
{
    const char *fn = map_fn_name(bit);
    lv_obj_add_flag(s_map_ring, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < s_map_npos && fn[0]; i++) {
        if (strcmp(s_map_pos[i].fn, fn)) continue;
        lv_obj_set_pos(s_map_ring, s_map_pos[i].x - s_map_pos[i].rx - 3, s_map_pos[i].y - s_map_pos[i].ry - 3);
        lv_obj_set_size(s_map_ring, 2 * s_map_pos[i].rx + 6, 2 * s_map_pos[i].ry + 6);
        lv_obj_remove_flag(s_map_ring, LV_OBJ_FLAG_HIDDEN);
        break;
    }
}

static void map_show_step(void)
{
    char buf[48];
    snprintf(buf, sizeof(buf), "Press %s", k_map_steps[s_map_step].name);
    lv_label_set_text(s_map_prompt, buf);
    map_ring(k_map_steps[s_map_step].bit);
    snprintf(buf, sizeof(buf), "Step %d of %d. No such button? Wait a moment.", s_map_step + 1, MAP_STEPS);
    lv_label_set_text(s_map_hint, buf);
    lv_bar_set_value(s_map_bar, s_map_step, LV_ANIM_OFF);
    s_map_since = esp_timer_get_time();
}

static void map_finish(void)
{
    s_map_step = -1;
    if (s_map_done >= 4) {
        /* Buttons not assigned keep their default, unless that function moved */
        for (int i = 0; i < LX_INPUT_MAP_BITS; i++) {
            if (s_map[i] != 0xFF) continue;
            bool taken = false;
            for (int j = 0; j < LX_INPUT_MAP_BITS; j++) taken |= s_map[j] == i;
            if (!taken) s_map[i] = (uint8_t)i;
        }
    }
    esp_err_t e = s_map_done >= 4 ? lx_input_pad_set_map(s_map_player, s_map) : ESP_OK;
    lx_input_flush();
    show_settings();
    if (s_map_done < 4) upd_message("Controller", "Fewer than 4 buttons pressed, nothing was changed.");
    else if (e != ESP_OK) upd_message("Controller", "The mapping could not be saved on the SD card.");
    else upd_message("Controller", "Mapping saved for this controller, in /sd/config/gamepads_mine.txt.");
}

static void map_tick(void)
{
    uint32_t raw = lx_input_pad_raw(s_map_player);
    lx_input_flush();
    if (!raw) s_map_armed = true;
    int64_t now = esp_timer_get_time();
    bool next = now - s_map_since > MAP_STEP_US;
    if (s_map_armed && raw) {
        int bit = __builtin_ctz(raw);
        if (bit < LX_INPUT_MAP_BITS && s_map[bit] == 0xFF) {
            s_map[bit] = k_map_steps[s_map_step].bit;
            s_map_done++;
            next = true;
        }
        s_map_armed = false;
    }
    if (!next) return;
    if (++s_map_step >= MAP_STEPS) map_finish();
    else map_show_step();
}

static void map_begin(void)
{
    memset(s_map, 0xFF, sizeof(s_map));
    s_map_done = 0;
    s_map_armed = false;
    s_map_step = 0;
    focus_clear_list();
    map_load_picture();
    map_layout(!lv_obj_has_flag(s_map_pic, LV_OBJ_FLAG_HIDDEN));
    lv_screen_load(s_map_scr);
    map_show_step();
}

/* A force-feedback wheel first gets its own settings: rotation and force strength (gamepads_mine.txt range= /
 * spring=, applied at once), then the button mapping if asked */
/* popup menu actions (on_menu_item) */
enum { ACT_CLOSE, ACT_OPEN, ACT_RENAME, ACT_DELETE, ACT_DELETE_YES, ACT_PICK, ACT_OUT, ACT_NEW_MOVE, ACT_FORGET,
       ACT_STORE_OPEN, ACT_REMOVE, ACT_REMOVE_YES, ACT_WHEEL_ROT, ACT_WHEEL_SPRING, ACT_WHEEL_MAP, ACT_WHEEL_DONE,
       ACT_TO_FOLDER /* last: + folder index */ };
static const uint16_t k_wheel_rot[] = { 200, 500, 900 };
static const struct { int pct; const char *name; } k_wheel_spring[] = {
    { 0, "Off" }, { 25, "Light" }, { 50, "Medium" }, { 75, "Strong" },
};
static void menu_open(const char *title, const char *text, int items);
static lv_obj_t *menu_add(const char *text, int act);

static void wheel_menu(void)
{
    uint16_t range;
    int spring;
    if (!lx_input_wheel_settings(s_map_player, &range, &spring)) {
        show_settings();
        return;
    }
    const char *sname = "Custom";
    for (size_t i = 0; i < sizeof(k_wheel_spring) / sizeof(k_wheel_spring[0]); i++)
        if (k_wheel_spring[i].pct == spring) sname = k_wheel_spring[i].name;
    papp_joystick_t j;
    lx_input_joystick(s_map_player, &j);
    char rot[40], spr[40];
    snprintf(rot, sizeof(rot), "Rotation: %u\xC2\xB0", (unsigned)range);
    snprintf(spr, sizeof(spr), "Force strength: %s", sname);
    menu_open(j.name[0] ? j.name : "Wheel", "Saved for this wheel. Games may change them while they run.", 4);
    menu_add(rot, ACT_WHEEL_ROT);
    menu_add(spr, ACT_WHEEL_SPRING);
    menu_add("Map buttons", ACT_WHEEL_MAP);
    menu_add("Done", ACT_WHEEL_DONE);
}

/* the next value of the list after the current one */
static void wheel_step(bool rot)
{
    uint16_t range;
    int spring;
    if (!lx_input_wheel_settings(s_map_player, &range, &spring)) return;
    if (rot) {
        size_t n = sizeof(k_wheel_rot) / sizeof(k_wheel_rot[0]), i = 0;
        while (i < n && k_wheel_rot[i] <= range) i++;
        range = k_wheel_rot[i < n ? i : 0];
    } else {
        size_t n = sizeof(k_wheel_spring) / sizeof(k_wheel_spring[0]), i = 0;
        while (i < n && k_wheel_spring[i].pct <= spring) i++;
        spring = k_wheel_spring[i < n ? i : 0].pct;
    }
    if (lx_input_wheel_set_settings(s_map_player, range, spring) != ESP_OK)
        ESP_LOGW(TAG, "wheel settings not saved");
}

static void on_map_start(lv_event_t *ev)
{
    s_map_player = lx_input_pad_first();
    if (s_map_player < 0) {
        upd_message("Controller", "Connect a USB controller first.");
        return;
    }
    uint16_t range;
    int spring;
    if (lx_input_wheel_settings(s_map_player, &range, &spring)) wheel_menu();
    else map_begin();
}

static void on_map_cancel(lv_event_t *ev)
{
    s_map_step = -1;
    lx_input_flush();
    show_settings();
}

static void on_map_reset(lv_event_t *ev)
{
    s_map_step = -1;
    lx_input_pad_set_map(s_map_player, NULL);
    lx_input_flush();
    show_settings();
    upd_message("Controller", "Your mapping is removed. This controller uses the shared database's, "
                "or its default buttons.");
}

static void build_map_screen(void)
{
    s_map_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_map_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_map_scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_map_scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_map_scr, LV_GRAD_DIR_VER, 0);
    lv_obj_t *t = label(s_map_scr, &lv_font_montserrat_28, C_TEXT, "Map controller");
    lv_obj_set_pos(t, 32, 26);
    s_map_prompt = label(s_map_scr, &lv_font_montserrat_48, C_ACCENT, "");
    lv_obj_align(s_map_prompt, LV_ALIGN_CENTER, 0, -40);
    s_map_hint = label(s_map_scr, &lv_font_montserrat_20, C_DIM, "");
    lv_obj_align(s_map_hint, LV_ALIGN_CENTER, 0, 20);
    s_map_bar = lv_bar_create(s_map_scr);
    lv_obj_set_size(s_map_bar, 600, 12);
    lv_obj_align(s_map_bar, LV_ALIGN_CENTER, 0, 70);
    lv_bar_set_range(s_map_bar, 0, MAP_STEPS);
    lv_obj_set_style_bg_color(s_map_bar, C_BLUE, LV_PART_INDICATOR);
    s_map_pic = lv_image_create(s_map_scr);
    lv_obj_set_size(s_map_pic, 400, 220);
    lv_obj_align(s_map_pic, LV_ALIGN_TOP_MID, 0, 56 + s_dy / 2);
    lv_obj_add_flag(s_map_pic, LV_OBJ_FLAG_HIDDEN);
    s_map_ring = lv_obj_create(s_map_pic);
    lv_obj_remove_style_all(s_map_ring);
    lv_obj_set_style_radius(s_map_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_map_ring, 4, 0);
    lv_obj_set_style_border_color(s_map_ring, C_ORANGE, 0);
    lv_obj_add_flag(s_map_ring, LV_OBJ_FLAG_HIDDEN);
    static const struct { const char *text; int x; lv_event_cb_t cb; } b[] = {
        { "Cancel", 200, on_map_cancel }, { "Reset to default", 420, on_map_reset },
    };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = lv_button_create(s_map_scr);
        lv_obj_set_pos(btn, b[i].x + s_dx / 2, 390 + s_dy);
        lv_obj_set_style_bg_color(btn, C_BLUE, 0);
        lv_obj_center(label(btn, &lv_font_montserrat_20, C_TEXT, b[i].text));
        lv_obj_add_event_cb(btn, b[i].cb, LV_EVENT_CLICKED, NULL);
    }
}

static lv_obj_t *s_crash_box, *s_crash_ok;

static void on_crash_ok(lv_event_t *ev)
{
    lv_msgbox_close(s_crash_box);
    s_crash_box = s_crash_ok = NULL;
    s_focused = NULL;
    if (lv_screen_active() == s_settings) show_settings();
    else if (!store_focus()) home_focus_list();
}

static void on_dev_switch(lv_event_t *ev)
{
    s_show_dev = lv_obj_has_state(s_dev_switch, LV_STATE_CHECKED);
    nvs_handle_t h;
    if (nvs_open("launcher", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "devapps", s_show_dev);
        nvs_commit(h);
        nvs_close(h);
    }
    scan_apps();                /* the grid is rebuilt when Settings closes */
    refresh_info();
}

static void on_bat_switch(lv_event_t *ev)
{
    s_bat_fitted = lv_obj_has_state(s_bat_switch, LV_STATE_CHECKED);
    nvs_handle_t h;
    if (nvs_open("launcher", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "battery", s_bat_fitted);
        nvs_commit(h);
        nvs_close(h);
    }
    refresh_info();
}

/* ── Wi-Fi screens ───────────────────────────────────────────── */

static lv_obj_t *s_wifi_btn, *s_wifi_scr, *s_wifi_status, *s_wifi_list, *s_wifi_tz, *s_wifi_chip;
static lv_obj_t *s_wifi_mode, *s_wifi_mode_note;
static lv_obj_t *s_wifi_scan, *s_wifi_forget, *s_wifi_back, *s_pw_scr, *s_pw_title, *s_pw_text;
static lv_obj_t *s_pw_kb, *s_find_kb;   /* the on-screen keyboards (onscreen_keyboards) */
static lv_obj_t *s_web_btn, *s_web_info, *s_dl_btn, *s_dl_info;

/* On-screen keyboard navigation (defined next to onscreen_keyboards, used from the builders) */
static void kb_shape(lv_obj_t *kb);
static lv_obj_t *screen_keyboard(void);
static void kb_move(lv_obj_t *kb, uint32_t key);
static void kb_enter(lv_obj_t *kb);
static bool s_wifi_scanning;
enum { PW_WIFI, PW_NEW_FOLDER, PW_RENAME, PW_CB };  /* s_pw_scr also asks for folder names, and for ui_ask_text */
static void (*s_pw_cb)(const char *text);
static int s_pw_mode;
static void folder_name_done(const char *name);
static EXT_RAM_BSS_ATTR lx_net_ap_t s_wifi_aps[LX_NET_MAX_APS];
static int s_wifi_sel;

/* A board without Wi-Fi (BSP_CAP_NO_WIFI, lx_net_has_wifi) is on its Ethernet port only: the same screen
 * ("Network and time") keeps the time zone, the file manager and DevLink, without scan, networks or ESP-NOW */
static bool wifi_off(void) { return lx_net_espnow_only() || !lx_net_has_wifi(); }
static const char *net_first(void) { return lx_net_has_wifi() ? "Connect to Wi-Fi first" : "Plug in an Ethernet cable first"; }

static void wifi_focus(void)
{
    /* Keep the focus on a button across a scan; list rows are rebuilt by it */
    lv_obj_t *keep = s_focused;
    bool fixed = keep == s_wifi_back || keep == s_wifi_scan || keep == s_wifi_forget || keep == s_web_btn ||
                 keep == s_wifi_tz || keep == s_wifi_mode || (keep && keep == s_dl_btn);
    if (wifi_off() && (keep == s_wifi_scan || keep == s_wifi_forget)) fixed = false;
    if (!lx_net_has_wifi() && keep == s_wifi_mode) fixed = false;
    if (fixed) lv_obj_remove_state(keep, LV_STATE_FOCUSED);
    focus_clear_list();
    focus_add(s_wifi_back);
    if (lx_net_has_wifi()) focus_add(s_wifi_mode);
    if (!wifi_off()) { focus_add(s_wifi_scan); focus_add(s_wifi_forget); }
    if (s_dl_btn) focus_add(s_dl_btn);
    focus_add(s_web_btn);
    focus_add(s_wifi_tz);
    if (!wifi_off()) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(s_wifi_list); i++)
            focus_add(lv_obj_get_child(s_wifi_list, i));
    }
    s_focused = NULL;
    focus_set(fixed && lv_screen_active() == s_wifi_scr ? keep : !lx_net_has_wifi() ? s_web_btn :
              lx_net_espnow_only() ? s_wifi_mode : s_wifi_scan);
}

static void on_wifi_scan(lv_event_t *ev)
{
    if (wifi_off()) return;
    s_wifi_scanning = true;
    lv_obj_clean(s_wifi_list);
    lx_net_scan();
}

static void wifi_mode_refresh(void)
{
    bool active = lx_net_espnow_only(), next = lx_net_espnow_next_boot();
    lv_label_set_text(lv_obj_get_child(s_wifi_mode, 0), next ? "ESP-NOW only: on" : "ESP-NOW only: off");
    lv_label_set_text(s_wifi_mode_note, active != next ? "Restart to apply." :
                     active ? "Wi-Fi scans and joins disabled." : "Normal Wi-Fi operation.");
    if (active) {
        lv_obj_add_state(s_wifi_scan, LV_STATE_DISABLED);
        lv_obj_add_state(s_wifi_forget, LV_STATE_DISABLED);
    }
}

static void on_wifi_mode(lv_event_t *ev)
{
    if (lx_net_set_espnow_only(!lx_net_espnow_next_boot()) != ESP_OK) {
        lv_label_set_text(s_wifi_mode_note, "Could not save setting.");
        return;
    }
    wifi_mode_refresh();
}

static void web_refresh(void);

static void on_wifi_open(lv_event_t *ev)
{
    lv_screen_load(s_wifi_scr);
    wifi_mode_refresh();
    web_refresh();
    if (!lx_net_has_wifi()) {
        lv_obj_clean(s_wifi_list);
        lv_list_add_text(s_wifi_list, "This board has no Wi-Fi: it uses its Ethernet port. With a cable plugged in, "
                                      "the Store, updates, the clock, the file manager and DevLink work over it.");
        wifi_focus();
    } else if (!lx_net_espnow_only()) { wifi_focus(); on_wifi_scan(NULL); }
    else {
        lv_obj_clean(s_wifi_list);
        lv_list_add_text(s_wifi_list, "ESP-NOW only: app controls the radio channel.");
        wifi_focus();
    }
}

static void on_wifi_back(lv_event_t *ev) { show_settings(); }
static void on_wifi_forget(lv_event_t *ev);

/* The file manager runs on the launcher's network connection, on request */

static void web_refresh(void)
{
    char buf[80] = "";
    if (lx_web_running()) snprintf(buf, sizeof(buf), "http://%s   PIN %s", lx_net_ip(), lx_web_pin());
    lv_label_set_text(s_web_info, buf);
    lv_label_set_text(lv_obj_get_child(s_web_btn, 0), lx_web_running() ? "Stop file manager" : "File manager");
    if (s_dl_btn) {                  /* DevLink over the network: papp_dev.py --host <ip> --token <PIN> */
        bool on = lx_devlink_network_enabled();
        if (!on) buf[0] = 0;
        else if (lx_net_ip()[0])
            snprintf(buf, sizeof(buf), "DevLink %s:%u   PIN %s", lx_net_ip(), lx_devlink_network_port(),
                     lx_devlink_network_pin());
        else snprintf(buf, sizeof(buf), "DevLink on, no network yet   PIN %s", lx_devlink_network_pin());
        lv_label_set_text(s_dl_info, buf);
        lv_label_set_text(lv_obj_get_child(s_dl_btn, 0), on ? "DevLink: on" : "DevLink: off");
        lv_obj_set_style_bg_color(s_dl_btn, on ? lv_color_hex(0x1E8E4E) : C_BLUE, 0);   /* green while on */
    }
}

static void on_dl_toggle(lv_event_t *ev)
{
    lx_devlink_network_set(!lx_devlink_network_enabled());
    web_refresh();
}

static void on_web_toggle(lv_event_t *ev)
{
    bool start = !lx_web_running();
    if (!start) lx_web_stop();
    else if (lx_net_ip()[0]) lx_web_start();        /* connected; the state may say scanning */
    web_refresh();
    if (start && !lx_web_running()) lv_label_set_text(s_web_info, net_first());
}

static void on_wifi_tz(lv_event_t *ev)
{
    lx_net_tz_set(lv_dropdown_get_selected(s_wifi_tz));
}

static void on_wifi_pick(lv_event_t *ev)
{
    s_wifi_sel = (int)(intptr_t)lv_event_get_user_data(ev);
    if (!s_wifi_aps[s_wifi_sel].secure) {
        lx_net_connect(s_wifi_aps[s_wifi_sel].ssid, "");
        return;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "Password for %s", s_wifi_aps[s_wifi_sel].ssid);
    s_pw_mode = PW_WIFI;
    lv_label_set_text(s_pw_title, buf);
    lv_textarea_set_password_mode(s_pw_text, true);
    lv_textarea_set_max_length(s_pw_text, 63);
    lv_textarea_set_text(s_pw_text, "");
    lv_screen_load(s_pw_scr);
    focus_clear_list();
}

static void pw_close(void)
{
    lv_textarea_set_text(s_pw_text, "");
    if (s_pw_mode == PW_CB) {               /* cancelled (pw_accept calls the callback itself) */
        void (*cb)(const char *) = s_pw_cb;
        s_pw_cb = NULL;
        if (cb) cb(NULL);
        return;
    }
    if (s_pw_mode == PW_WIFI) {
        lv_screen_load(s_wifi_scr);
        wifi_focus();
    } else {
        lv_screen_load(s_home);
        s_focused = NULL;
        home_focus_list();
    }
}

static void pw_accept(void)
{
    char text[64];
    snprintf(text, sizeof(text), "%s", lv_textarea_get_text(s_pw_text));
    if (s_pw_mode == PW_CB) {
        void (*cb)(const char *) = s_pw_cb;
        s_pw_cb = NULL;
        lv_textarea_set_text(s_pw_text, "");
        if (cb) cb(text);
        return;
    }
    if (s_pw_mode == PW_WIFI) lx_net_connect(s_wifi_aps[s_wifi_sel].ssid, text);
    pw_close();
    if (s_pw_mode != PW_WIFI) folder_name_done(text);
}

static void on_pw_key(lv_event_t *ev)
{
    if (lv_event_get_code(ev) == LV_EVENT_READY) pw_accept();
    else pw_close();
}

static lv_obj_t *wifi_button(lv_obj_t *parent, int x, int y, int w, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 44);
    lv_obj_set_style_bg_color(b, C_BLUE, 0);
    lv_obj_set_style_outline_width(b, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(b, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(b, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(b, &lv_font_montserrat_20, C_TEXT, text));
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

static void build_wifi_screens(void)
{
    s_wifi_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_wifi_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_wifi_scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_wifi_scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_wifi_scr, LV_GRAD_DIR_VER, 0);
    s_wifi_back = wifi_button(s_wifi_scr, 16, 14, 56, LV_SYMBOL_LEFT, on_wifi_back);
    lv_obj_t *t = label(s_wifi_scr, &lv_font_montserrat_28, C_TEXT, lx_net_has_wifi() ? "Wi-Fi and time" : "Network and time");
    lv_obj_set_pos(t, 92, 20);
    s_wifi_status = label(s_wifi_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_wifi_status, 24, 72);
    s_wifi_scan = wifi_button(s_wifi_scr, 24, 104, 120, "Scan", on_wifi_scan);
    s_wifi_forget = wifi_button(s_wifi_scr, 160, 104, 200, "Forget network", on_wifi_forget);
    s_web_btn = wifi_button(s_wifi_scr, 500 + s_dx, 14, 276, "File manager", on_web_toggle);
    s_web_info = label(s_wifi_scr, &lv_font_montserrat_16, C_ACCENT, "");
    lv_obj_set_pos(s_web_info, 500 + s_dx, 72);
    if (lx_devlink_network_available()) {      /* papp_dev.py over the network, off until switched on */
        s_dl_btn = wifi_button(s_wifi_scr, 330 + s_dx, 14, 156, "DevLink: off", on_dl_toggle);
        s_dl_info = label(s_wifi_scr, &lv_font_montserrat_16, C_ACCENT, "");
        lv_obj_set_pos(s_dl_info, 360 + s_dx, 450 + s_dy);
    }
    lv_obj_t *z = label(s_wifi_scr, &lv_font_montserrat_16, C_TEXT, "Time zone");
    lv_obj_set_pos(z, 390 + s_dx, 116);
    s_wifi_tz = lv_dropdown_create(s_wifi_scr);
    lv_obj_set_pos(s_wifi_tz, 484 + s_dx, 104);
    lv_obj_set_width(s_wifi_tz, 292);
    lv_dropdown_clear_options(s_wifi_tz);
    for (int i = 0; i < lx_net_tz_count(); i++)
        lv_dropdown_add_option(s_wifi_tz, lx_net_tz_name(i), LV_DROPDOWN_POS_LAST);
    lv_dropdown_set_selected(s_wifi_tz, lx_net_tz_get());
    lv_obj_set_style_outline_width(s_wifi_tz, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_wifi_tz, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(s_wifi_tz, on_wifi_tz, LV_EVENT_VALUE_CHANGED, NULL);
    s_wifi_mode = wifi_button(s_wifi_scr, 24, 154, 264, "ESP-NOW only: off", on_wifi_mode);
    s_wifi_mode_note = label(s_wifi_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_wifi_mode_note, 304, 168);
    wifi_mode_refresh();
    if (!lx_net_has_wifi()) {           /* Ethernet only: no scan, networks or ESP-NOW */
        lv_obj_add_flag(s_wifi_scan, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_wifi_forget, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_wifi_mode, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_wifi_mode_note, LV_OBJ_FLAG_HIDDEN);
    }
    s_wifi_list = lv_list_create(s_wifi_scr);
    lv_obj_set_pos(s_wifi_list, 24, 208);
    lv_obj_set_size(s_wifi_list, 752 + s_dx, 234 + s_dy);
    s_wifi_chip = label(s_wifi_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_wifi_chip, 24, 450 + s_dy);
    lv_obj_set_style_bg_color(s_wifi_list, C_PANEL, 0);
    lv_obj_set_style_border_color(s_wifi_list, C_BORDER, 0);

    s_pw_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_pw_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_pw_scr, C_BG_TOP, 0);
    s_pw_title = label(s_pw_scr, &lv_font_montserrat_20, C_TEXT, "");
    lv_obj_set_pos(s_pw_title, 24, 16);
    s_pw_text = lv_textarea_create(s_pw_scr);
    lv_obj_set_pos(s_pw_text, 24, 52);
    lv_obj_set_size(s_pw_text, 752 + s_dx, 52);
    lv_textarea_set_one_line(s_pw_text, true);
    lv_textarea_set_password_mode(s_pw_text, true);
    lv_textarea_set_max_length(s_pw_text, 63);
    lv_obj_t *kb = s_pw_kb = lv_keyboard_create(s_pw_scr);
    lv_obj_set_size(kb, 800 + s_dx, 360);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_28, LV_PART_ITEMS);    /* the default is tiny on keys this big */
    lv_obj_set_style_text_font(s_pw_text, &lv_font_montserrat_24, 0);
    lv_keyboard_set_textarea(kb, s_pw_text);
    kb_shape(kb);
    lv_obj_add_event_cb(kb, on_pw_key, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, on_pw_key, LV_EVENT_CANCEL, NULL);
}

/* ── Clock setup (boards with an RTC) ───────────────────────────────────
 * Opened from the clock on the home screen. The time is entered as local time
 * in the chosen zone; the RTC keeps the matching UTC. */

enum { CF_DAY, CF_MONTH, CF_YEAR, CF_HOUR, CF_MIN, CF_N };
static const struct { const char *name; int w; } k_clk_fields[CF_N] = {
    { "Day", 110 }, { "Month", 110 }, { "Year", 150 }, { "Hour", 110 }, { "Minute", 110 },
};
static lv_obj_t *s_clk_scr, *s_clk_back, *s_clk_tz, *s_clk_sync, *s_clk_cancel, *s_clk_save;
static lv_obj_t *s_clk_box[CF_N], *s_clk_val[CF_N], *s_clk_note;
static int s_clk[CF_N];

static int clk_days(int month, int year)
{
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return d[month - 1] + (month == 2 && leap);
}

static void clk_show(void)
{
    int dmax = clk_days(s_clk[CF_MONTH], s_clk[CF_YEAR]);
    if (s_clk[CF_DAY] > dmax) s_clk[CF_DAY] = dmax;
    for (int i = 0; i < CF_N; i++)
        lv_label_set_text_fmt(s_clk_val[i], i == CF_YEAR ? "%d" : "%02d", s_clk[i]);
}

static void clk_load(void)
{
    time_t now = time(NULL);
    struct tm tm;
    if (now < 1704067200) now = 1767268800;         /* not set: 2026-01-01 12:00 */
    localtime_r(&now, &tm);
    s_clk[CF_DAY] = tm.tm_mday;
    s_clk[CF_MONTH] = tm.tm_mon + 1;
    s_clk[CF_YEAR] = tm.tm_year + 1900;
    s_clk[CF_HOUR] = tm.tm_hour;
    s_clk[CF_MIN] = tm.tm_min;
    clk_show();
}

/* +1 / -1 on a field, wrapping around its range */
static void clk_step(int f, int d)
{
    static const int lo[CF_N] = { 1, 1, 2024, 0, 0 }, hi_fixed[CF_N] = { 0, 12, 2099, 23, 59 };
    int hi = f == CF_DAY ? clk_days(s_clk[CF_MONTH], s_clk[CF_YEAR]) : hi_fixed[f];
    int v = s_clk[f] + d;
    s_clk[f] = v > hi ? lo[f] : v < lo[f] ? hi : v;
    clk_show();
    lv_label_set_text(s_clk_note, "");
}

static int clk_field_of(lv_obj_t *o)
{
    for (int i = 0; i < CF_N; i++) if (o && s_clk_box[i] == o) return i;
    return -1;
}

/* Touch: the upper half of a field counts up, the lower half down */
static void on_clk_box(lv_event_t *ev)
{
    lv_obj_t *box = lv_event_get_target(ev);
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(box, &a);
    clk_step(clk_field_of(box), p.y < (a.y1 + a.y2) / 2 ? 1 : -1);
    focus_set(box);
}

static void clk_focus(void)
{
    focus_clear_list();
    focus_add(s_clk_back);
    focus_add(s_clk_tz);
    for (int i = 0; i < CF_N; i++) focus_add(s_clk_box[i]);
    focus_add(s_clk_sync);
    focus_add(s_clk_cancel);
    focus_add(s_clk_save);
    s_focused = NULL;
    focus_set(s_clk_box[CF_HOUR]);
}

/* the note under the fields until something else is said there */
static void clk_note_default(void)
{
    lv_label_set_text(s_clk_note, !lx_net_tz_get() ? "Choose your time zone first, then set the local time." :
                                  (bsp_info()->caps & BSP_CAP_RTC) ? "" :
                                  lx_net_has_wifi() ? "No clock chip on this board: Wi-Fi sets the time at every start." :
                                  "No clock chip on this board: the network sets the time at every start.");
}

static void on_clk_open(lv_event_t *ev)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    lv_dropdown_set_selected(s_clk_tz, lx_net_tz_get());
    clk_load();
    clk_note_default();
    lv_screen_load(s_clk_scr);
    clk_focus();
}

static void (*s_clk_cb)(bool saved);      /* opened by ui_clock_open: where it goes back to */

static void clk_leave(bool saved)
{
    void (*cb)(bool) = s_clk_cb;
    s_clk_cb = NULL;
    if (cb) cb(saved);
    else show_home();
}

static void on_clk_close(lv_event_t *ev)
{
    clk_leave(false);
}

static void on_clk_tz(lv_event_t *ev)
{
    lx_net_tz_set(lv_dropdown_get_selected(s_clk_tz));
    lv_dropdown_set_selected(s_wifi_tz, lv_dropdown_get_selected(s_clk_tz));
    clk_load();                                     /* the same moment in the new zone */
    clk_note_default();
}

static void clk_after_sync(lv_timer_t *t)
{
    clk_load();
    lv_label_set_text(s_clk_note, "Time taken from the internet and saved.");
}

static void on_clk_sync(lv_event_t *ev)
{
    if (lx_net_state() != LX_NET_CONNECTED) {
        lv_label_set_text(s_clk_note, lx_net_has_wifi() ? "Connect to Wi-Fi first (Settings, Wi-Fi)." :
                                      "Plug in an Ethernet cable first.");
        return;
    }
    lx_net_time_sync();
    lv_label_set_text(s_clk_note, "Asking the internet for the time...");
    lv_timer_t *t = lv_timer_create(clk_after_sync, 3000, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static void update_status(lv_timer_t *t);

static void on_clk_save(lv_event_t *ev)
{
    struct tm tm = {
        .tm_year = s_clk[CF_YEAR] - 1900, .tm_mon = s_clk[CF_MONTH] - 1, .tm_mday = s_clk[CF_DAY],
        .tm_hour = s_clk[CF_HOUR], .tm_min = s_clk[CF_MIN], .tm_isdst = -1,    /* the zone decides summer time */
    };
    time_t t = mktime(&tm);
    struct timeval tv = { .tv_sec = t };
    settimeofday(&tv, NULL);
    bool rtc = bsp_info()->caps & BSP_CAP_RTC;
    esp_err_t err = rtc ? bsp_rtc_set(t) : ESP_OK;     /* no RTC: kept until power-off */
    ESP_LOGI(TAG, "clock set by hand, RTC %s", rtc ? esp_err_to_name(err) : "none");
    update_status(NULL);
    if (err == ESP_OK) clk_leave(true);
    else lv_label_set_text(s_clk_note, "The clock is set, but the RTC did not take it.");
}

static void build_clock_screen(void)
{
    s_clk_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_clk_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_clk_scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_clk_scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_clk_scr, LV_GRAD_DIR_VER, 0);
    s_clk_back = wifi_button(s_clk_scr, 16, 14, 56, LV_SYMBOL_LEFT, on_clk_close);
    lv_obj_set_pos(label(s_clk_scr, &lv_font_montserrat_28, C_TEXT, "Date and time"), 92, 20);

    lv_obj_set_pos(label(s_clk_scr, &lv_font_montserrat_20, C_TEXT, "Time zone"), 24, 96);
    s_clk_tz = lv_dropdown_create(s_clk_scr);
    lv_obj_set_pos(s_clk_tz, 150, 84);
    lv_obj_set_width(s_clk_tz, 292);
    lv_dropdown_clear_options(s_clk_tz);
    for (int i = 0; i < lx_net_tz_count(); i++)
        lv_dropdown_add_option(s_clk_tz, lx_net_tz_name(i), LV_DROPDOWN_POS_LAST);
    lv_obj_set_style_outline_width(s_clk_tz, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_clk_tz, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(s_clk_tz, on_clk_tz, LV_EVENT_VALUE_CHANGED, NULL);

    int total = -20, gap = 20;
    for (int i = 0; i < CF_N; i++) total += k_clk_fields[i].w + gap;
    int x = (800 + s_dx - total) / 2, y = 180 + s_dy / 3;
    for (int i = 0; i < CF_N; i++) {
        int w = k_clk_fields[i].w;
        lv_obj_t *n = label(s_clk_scr, &lv_font_montserrat_16, C_DIM, k_clk_fields[i].name);
        lv_obj_set_width(n, w);
        lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(n, x, y - 26);
        lv_obj_t *b = s_clk_box[i] = panel(s_clk_scr, x, y, w, 120, 14);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        focus_style(b, 14);
        lv_obj_add_event_cb(b, on_clk_box, LV_EVENT_CLICKED, NULL);
        lv_obj_align(label(b, &lv_font_montserrat_16, C_DIM, LV_SYMBOL_UP), LV_ALIGN_TOP_MID, 0, 6);
        lv_obj_align(label(b, &lv_font_montserrat_16, C_DIM, LV_SYMBOL_DOWN), LV_ALIGN_BOTTOM_MID, 0, -6);
        s_clk_val[i] = label(b, &lv_font_montserrat_48, C_TEXT, "");
        lv_obj_center(s_clk_val[i]);
        x += w + gap;
    }
    lv_obj_t *hint = label(s_clk_scr, &lv_font_montserrat_16, C_DIM,
                           "Left / right picks a field or the time zone, up / down changes it.\n"
                           "A goes to Save. Touch: tap the top or bottom of a field.");
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);     /* one line is wider than the 4.3" */
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, y + 132);
    s_clk_note = label(s_clk_scr, &lv_font_montserrat_16, C_ACCENT, "");
    lv_obj_align(s_clk_note, LV_ALIGN_TOP_MID, 0, y + 178);

    int by = 400 + s_dy;
    s_clk_sync = wifi_button(s_clk_scr, 24, by, 260, LV_SYMBOL_REFRESH " Sync from internet", on_clk_sync);
    s_clk_cancel = wifi_button(s_clk_scr, 504 + s_dx, by, 128, "Cancel", on_clk_close);
    s_clk_save = wifi_button(s_clk_scr, 648 + s_dx, by, 128, "Save", on_clk_save);
}

static void wifi_tick(void)
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (lv_screen_active() != s_wifi_scr || now - last < 300000) return;
    last = now;
    char buf[96];
    if (!lx_net_has_wifi()) {
        if (lx_net_state() == LX_NET_CONNECTED) snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Ethernet, address %s", lx_net_ip());
        else snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " No Ethernet link: plug in a cable.");
        lv_label_set_text(s_wifi_status, buf);
        lv_label_set_text(s_wifi_chip, "");
        return;
    }
    switch (lx_net_state()) {
    case LX_NET_CONNECTED:
        snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " Connected to %s, %s", lx_net_ssid(), lx_net_ip());
        break;
    case LX_NET_CONNECTING:
        snprintf(buf, sizeof(buf), "Connecting to %s...", lx_net_ssid());
        break;
    case LX_NET_SCANNING: snprintf(buf, sizeof(buf), "Scanning..."); break;
    case LX_NET_FAILED:
        snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Could not join %s. Check the password.", lx_net_ssid());
        break;
    case LX_NET_NO_RADIO: snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " The Wi-Fi chip did not answer."); break;
    case LX_NET_IDLE: snprintf(buf, sizeof(buf), "Not connected"); break;
    default: snprintf(buf, sizeof(buf), s_wifi_scanning ? "Starting the radio..." : "Radio off"); break;
    }
    lv_label_set_text(s_wifi_status, buf);
    const char *c6 = lx_c6_version();
    snprintf(buf, sizeof(buf), "Wi-Fi chip firmware %s (launcher: esp_hosted %s)",
             !c6[0] ? "-" : c6[0] == '?' ? "unknown" : c6, lx_c6_host_version());
    lv_label_set_text(s_wifi_chip, buf);
    if (!s_wifi_scanning) return;
    int n = lx_net_scan_results(s_wifi_aps, LX_NET_MAX_APS);
    if (n < 0) return;
    s_wifi_scanning = false;
    for (int i = 0; i < n; i++) {
        snprintf(buf, sizeof(buf), "%s  (%d dBm%s)", s_wifi_aps[i].ssid, s_wifi_aps[i].rssi,
                 s_wifi_aps[i].secure ? ", password" : ", open");
        lv_obj_t *b = lv_list_add_button(s_wifi_list, LV_SYMBOL_WIFI, buf);
        lv_obj_set_style_outline_width(b, 2, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_color(b, C_ACCENT, LV_STATE_FOCUSED);
        lv_obj_add_event_cb(b, on_wifi_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    if (!n) lv_list_add_text(s_wifi_list, "No networks found");
    wifi_focus();
}

/* ── Bluetooth: speaker and gamepads (Bluedroid boards with a USB Bluetooth dongle) ─────
 * The launcher's sound goes to the speaker while it is connected (lx_bt_speaker.c); paired
 * gamepads are players like USB ones (lx_bt_pads.c). One scan for both: a peripheral picked
 * from the list pairs as a controller, anything else as the speaker. */

static lv_obj_t *s_bt_btn, *s_bt_scr, *s_bt_status, *s_bt_pads, *s_bt_list, *s_bt_note;
static lv_obj_t *s_bt_back, *s_bt_scan, *s_bt_onoff, *s_bt_forget, *s_bt_padforget;
static bool s_bt_scanning;
static EXT_RAM_BSS_ATTR lx_bt_found_t s_bt_found[LX_BT_MAX_FOUND];

static void bt_focus(void)
{
    lv_obj_t *keep = s_focused;
    bool fixed = keep == s_bt_back || keep == s_bt_scan || keep == s_bt_onoff || keep == s_bt_forget ||
                 keep == s_bt_padforget;
    if (fixed) lv_obj_remove_state(keep, LV_STATE_FOCUSED);
    focus_clear_list();
    focus_add(s_bt_back);
    focus_add(s_bt_scan);
    focus_add(s_bt_onoff);
    focus_add(s_bt_forget);
    focus_add(s_bt_padforget);
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_bt_list); i++)
        focus_add(lv_obj_get_child(s_bt_list, i));
    s_focused = NULL;
    focus_set(fixed && lv_screen_active() == s_bt_scr ? keep : s_bt_scan);
}

static void on_bt_scan(lv_event_t *ev)
{
    lv_obj_clean(s_bt_list);
    if (lx_bt_speaker_scan()) {
        s_bt_scanning = true;
        lv_list_add_text(s_bt_list, "Searching... (put the speaker or controller in pairing mode)");
    } else {
        lv_list_add_text(s_bt_list, "Plug a USB Bluetooth dongle into the board first");
    }
    bt_focus();
}

static void on_bt_open(lv_event_t *ev)
{
    lv_screen_load(s_bt_scr);
    lv_obj_clean(s_bt_list);
    bt_focus();
    lx_bt_pad_t pads[1];
    if (!lx_bt_speaker_name()[0] && !lx_bt_pads_list(pads, 1) && lx_bt_dongle_present()) on_bt_scan(NULL);
}

static void on_bt_back(lv_event_t *ev) { show_settings(); }

static void on_bt_onoff(lv_event_t *ev)
{
    if (lx_bt_speaker_name()[0]) lx_bt_speaker_enable(!lx_bt_speaker_enabled());
}

static void on_bt_forget(lv_event_t *ev) { lx_bt_speaker_forget(); }
static void on_bt_padforget(lv_event_t *ev) { lx_bt_pads_forget_all(); }

static void on_bt_pick(lv_event_t *ev)
{
    int i = (int)(intptr_t)lv_event_get_user_data(ev);
    if (s_bt_found[i].hid) lx_bt_pads_pair(&s_bt_found[i]);
    else lx_bt_speaker_pick(s_bt_found[i].addr, s_bt_found[i].name);
}

static void build_bt_screen(void)
{
    s_bt_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_bt_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_bt_scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_bt_scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_bt_scr, LV_GRAD_DIR_VER, 0);
    s_bt_back = wifi_button(s_bt_scr, 16, 14, 56, LV_SYMBOL_LEFT, on_bt_back);
    lv_obj_t *t = label(s_bt_scr, &lv_font_montserrat_28, C_TEXT, "Bluetooth");
    lv_obj_set_pos(t, 92, 20);
    s_bt_status = label(s_bt_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_bt_status, 24, 70);
    lv_obj_set_width(s_bt_status, 752 + s_dx);
    lv_label_set_long_mode(s_bt_status, LV_LABEL_LONG_DOT);
    s_bt_pads = label(s_bt_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_bt_pads, 24, 94);
    lv_obj_set_width(s_bt_pads, 752 + s_dx);
    lv_label_set_long_mode(s_bt_pads, LV_LABEL_LONG_DOT);
    s_bt_scan = wifi_button(s_bt_scr, 24, 122, 120, "Scan", on_bt_scan);
    s_bt_onoff = wifi_button(s_bt_scr, 156, 122, 170, "Connect", on_bt_onoff);
    s_bt_forget = wifi_button(s_bt_scr, 338, 122, 210, "Forget speaker", on_bt_forget);
    s_bt_padforget = wifi_button(s_bt_scr, 560, 122, 216 + s_dx, "Forget controllers", on_bt_padforget);
    s_bt_list = lv_list_create(s_bt_scr);
    lv_obj_set_pos(s_bt_list, 24, 178);
    lv_obj_set_size(s_bt_list, 752 + s_dx, 264 + s_dy);
    lv_obj_set_style_bg_color(s_bt_list, C_PANEL, 0);
    lv_obj_set_style_border_color(s_bt_list, C_BORDER, 0);
    s_bt_note = label(s_bt_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_bt_note, 24, 450 + s_dy);
    lv_obj_set_width(s_bt_note, 752 + s_dx);
    lv_label_set_long_mode(s_bt_note, LV_LABEL_LONG_DOT);
}

static void bt_tick(void)
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (!s_bt_scr || lv_screen_active() != s_bt_scr || now - last < 300000) return;
    last = now;
    char buf[128];
    const char *spk = lx_bt_speaker_name();
    static const char *const k_state[] = {
        [LX_BT_SPK_OFF] = "off", [LX_BT_SPK_NO_DONGLE] = "waiting for a USB Bluetooth dongle",
        [LX_BT_SPK_CONNECTING] = "connecting...", [LX_BT_SPK_CONNECTED] = "connected",
        [LX_BT_SPK_PLAYING] = "playing: the launcher's sound goes here",
        [LX_BT_SPK_RETRY] = "not connected, trying again",
    };
    lx_bt_pad_t pads[LX_BT_MAX_PADS];
    int np = lx_bt_pads_list(pads, LX_BT_MAX_PADS), linked = 0;
    for (int i = 0; i < np; i++) linked += pads[i].connected;
    if (!lx_bt_dongle_present())
        snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " No USB Bluetooth dongle. The Wi-Fi chip has no Bluetooth audio.");
    else if (!spk[0])
        snprintf(buf, sizeof(buf), LV_SYMBOL_AUDIO " %s. No speaker yet: Scan and pick one.", lx_bt_dongle_name());
    else if (lx_bt_speaker_state() == LX_BT_SPK_RETRY && linked)     /* lx_bt_speaker.c: slower calls then */
        snprintf(buf, sizeof(buf), LV_SYMBOL_AUDIO " %s: not connected. With a controller connected it "
                 "is tried every minute or two, while nobody plays (switch the speaker on, or Disconnect + Connect "
                 "to try now)", spk);
    else
        snprintf(buf, sizeof(buf), LV_SYMBOL_AUDIO " %s: %s", spk, k_state[lx_bt_speaker_state()]);
    lv_label_set_text(s_bt_status, buf);
    if (lx_bt_pads_pairing())
        snprintf(buf, sizeof(buf), LV_SYMBOL_KEYBOARD " Pairing the controller...");
    else if (!np)
        snprintf(buf, sizeof(buf), LV_SYMBOL_KEYBOARD " No controllers yet: put one in pairing mode, Scan and pick it.");
    else {
        int o = snprintf(buf, sizeof(buf), LV_SYMBOL_KEYBOARD " ");
        for (int i = 0; i < np && o < (int)sizeof(buf); i++)
            o += snprintf(buf + o, sizeof(buf) - o, "%s%.20s (%s)", i ? ", " : "", pads[i].name,
                          pads[i].connected ? "connected" : "press its home button");
    }
    lv_label_set_text(s_bt_pads, buf);
    lv_label_set_text(lv_obj_get_child(s_bt_onoff, 0), lx_bt_speaker_enabled() ? "Disconnect" : "Connect");
    lv_label_set_text(s_bt_note, lx_bt_pads_error()[0] ? lx_bt_pads_error() : lx_bt_speaker_error());
    if (!s_bt_scanning) return;
    int n = lx_bt_speaker_results(s_bt_found, LX_BT_MAX_FOUND);
    if (n < 0) return;
    s_bt_scanning = false;
    lv_obj_clean(s_bt_list);
    for (int pass = 0; pass < 3; pass++)            /* speakers and headphones, controllers, the rest */
        for (int i = 0; i < n; i++) {
            const lx_bt_found_t *f = &s_bt_found[i];
            if ((f->audio ? 0 : f->hid ? 1 : 2) != pass) continue;
            const char *what = f->audio ? "" : f->hid ? (f->ble ? ", BLE controller" : ", controller") : ", not audio";
            if (f->name[0]) snprintf(buf, sizeof(buf), "%s  (%d dBm%s)", f->name, f->rssi, what);
            else snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X  (%d dBm%s)", f->addr[0], f->addr[1],
                          f->addr[2], f->addr[3], f->addr[4], f->addr[5], f->rssi, what);
            lv_obj_t *b = lv_list_add_button(s_bt_list, f->audio ? LV_SYMBOL_AUDIO : f->hid ? LV_SYMBOL_KEYBOARD
                                                                                  : LV_SYMBOL_BLUETOOTH, buf);
            lv_obj_set_style_outline_width(b, 2, LV_STATE_FOCUSED);
            lv_obj_set_style_outline_color(b, C_ACCENT, LV_STATE_FOCUSED);
            lv_obj_add_event_cb(b, on_bt_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        }
    if (!n) lv_list_add_text(s_bt_list, "Nothing found. Is the speaker or controller in pairing mode?");
    bt_focus();
}

static lv_obj_t *s_update_btn;
static void on_upd_check(lv_event_t *ev);
static lv_obj_t *s_menu;
static void menu_open(const char *title, const char *text, int items);
static lv_obj_t *menu_add(const char *text, int act);

static void build_settings(void)
{
    s_settings = lv_obj_create(NULL);
    lv_obj_remove_flag(s_settings, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_settings, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_settings, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_settings, LV_GRAD_DIR_VER, 0);

    s_back = lv_obj_create(s_settings);
    lv_obj_remove_style_all(s_back);
    lv_obj_set_pos(s_back, 16, 14);
    lv_obj_set_size(s_back, 56, 56);
    lv_obj_add_flag(s_back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(s_back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_back, lv_color_hex(0x16243D), 0);
    focus_style(s_back, 14);
    lv_obj_t *bi = label(s_back, &lv_font_montserrat_28, C_TEXT, LV_SYMBOL_LEFT);
    lv_obj_center(bi);
    lv_obj_add_event_cb(s_back, on_back_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *t = label(s_settings, &lv_font_montserrat_28, C_TEXT, "Settings");
    lv_obj_set_pos(t, 92, 26);

    /* top right: SD card unmount / mount, and Shut down */
    s_off_btn = lv_button_create(s_settings);
    lv_obj_set_size(s_off_btn, 170, 52);
    lv_obj_set_pos(s_off_btn, 776 + s_dx - 170, 14);
    lv_obj_set_style_bg_color(s_off_btn, lv_color_hex(0xB03A3A), 0);
    lv_obj_set_style_outline_width(s_off_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_off_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_off_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_off_btn, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_POWER " Shut down"));
    lv_obj_add_event_cb(s_off_btn, on_off_click, LV_EVENT_CLICKED, NULL);
    s_sd_btn = lv_button_create(s_settings);
    lv_obj_set_size(s_sd_btn, 190, 52);
    lv_obj_set_pos(s_sd_btn, 776 + s_dx - 170 - 10 - 190, 14);
    lv_obj_set_style_bg_color(s_sd_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_sd_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_sd_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_sd_btn, 3, LV_STATE_FOCUSED);
    s_sd_btn_text = label(s_sd_btn, &lv_font_montserrat_20, C_TEXT, "");
    lv_obj_center(s_sd_btn_text);
    lv_obj_add_event_cb(s_sd_btn, on_sdmount_click, LV_EVENT_CLICKED, NULL);
    sd_btn_show();
    if (usb_storage_supported()) {
        s_usb_storage_btn = lv_button_create(s_settings);
        lv_obj_set_size(s_usb_storage_btn, 164, 52);
        lv_obj_set_pos(s_usb_storage_btn, 776 + s_dx - 170 - 10 - 190 - 10 - 164, 14);
        lv_obj_set_style_bg_color(s_usb_storage_btn, C_BLUE, 0);
        focus_style(s_usb_storage_btn, 8);
        lv_obj_center(label(s_usb_storage_btn, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_USB " USB SD"));
        lv_obj_add_event_cb(s_usb_storage_btn, on_usb_storage_click, LV_EVENT_CLICKED, NULL);
    }

    s_vol_slider = settings_row(s_settings, 80, "Volume", LV_SYMBOL_VOLUME_MAX, 0, 100, s_volume, &s_vol_val);
    s_bri_slider = settings_row(s_settings, 150, "Brightness", LV_SYMBOL_IMAGE, 10, 100, s_brightness, &s_bri_val);

    lv_obj_t *dev = panel(s_settings, 24, 220, 752 + s_dx, 52, 14);
    lv_obj_t *di = label(dev, &lv_font_montserrat_24, C_ACCENT, LV_SYMBOL_LIST);
    lv_obj_set_pos(di, 18, 13);
    lv_obj_t *dt = label(dev, &lv_font_montserrat_20, C_TEXT, "Developer apps");
    lv_obj_set_pos(dt, 60, 14);
    s_dev_switch = lv_switch_create(dev);
    lv_obj_set_pos(s_dev_switch, 228, 10);
    /* Start at boot: the app picked in the search screen (autostart_pick), or none */
    lv_obj_t *at = label(dev, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_PLAY " At boot");
    lv_obj_set_pos(at, 330, 14);
    s_auto_btn = lv_button_create(dev);
    lv_obj_set_pos(s_auto_btn, 460, 6);
    /* A board that can't tell whether a battery is fitted asks here (the 7": s_dx = 224 leaves room) */
    const bool bat_ask = (bsp_info()->caps & BSP_CAP_BATTERY_ASK) && s_dx >= 200;
    lv_obj_set_size(s_auto_btn, bat_ask ? 280 : 280 + s_dx, 40);
    lv_obj_set_style_bg_color(s_auto_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_auto_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_auto_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_auto_btn, 3, LV_STATE_FOCUSED);
    s_auto_val = label(s_auto_btn, &lv_font_montserrat_20, C_TEXT, "");
    lv_obj_set_width(s_auto_val, bat_ask ? 260 : 260 + s_dx);
    lv_label_set_long_mode(s_auto_val, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_auto_val, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_auto_val);
    lv_obj_add_event_cb(s_auto_btn, on_auto_click, LV_EVENT_CLICKED, NULL);
    autostart_show();
    if (bat_ask) {
        lv_obj_set_pos(label(dev, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_BATTERY_FULL " Battery"), 760, 14);
        s_bat_switch = lv_switch_create(dev);
        lv_obj_set_pos(s_bat_switch, 760 + 128, 10);
        lv_obj_set_style_bg_color(s_bat_switch, C_BLUE, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_outline_width(s_bat_switch, 3, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_color(s_bat_switch, C_ACCENT, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_pad(s_bat_switch, 6, LV_STATE_FOCUSED);
        if (s_bat_fitted) lv_obj_add_state(s_bat_switch, LV_STATE_CHECKED);
        lv_obj_add_event_cb(s_bat_switch, on_bat_switch, LV_EVENT_VALUE_CHANGED, NULL);
    }
    lv_obj_set_style_bg_color(s_dev_switch, C_BLUE, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_outline_width(s_dev_switch, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_dev_switch, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_dev_switch, 6, LV_STATE_FOCUSED);
    if (s_show_dev) lv_obj_add_state(s_dev_switch, LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_dev_switch, on_dev_switch, LV_EVENT_VALUE_CHANGED, NULL);
    int nb = lx_bt_supported() ? 4 : 3;        /* the buttons that share the row */
    int bw = (752 + s_dx - (nb - 1) * 10) / nb;
    s_map_btn = lv_button_create(s_settings);
    lv_obj_set_pos(s_map_btn, 24, 278);
    lv_obj_set_size(s_map_btn, bw, 52);
    lv_obj_set_style_bg_color(s_map_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_map_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_map_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_map_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_map_btn, &lv_font_montserrat_20, C_TEXT, "Map controller"));
    lv_obj_add_event_cb(s_map_btn, on_map_start, LV_EVENT_CLICKED, NULL);
    build_map_screen();
    s_wifi_btn = lv_button_create(s_settings);
    lv_obj_set_pos(s_wifi_btn, 24 + bw + 10, 278);
    lv_obj_set_size(s_wifi_btn, bw, 52);
    lv_obj_set_style_bg_color(s_wifi_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_wifi_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_wifi_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_wifi_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_wifi_btn, &lv_font_montserrat_20, C_TEXT, lx_net_has_wifi() ? LV_SYMBOL_WIFI " Wi-Fi" : "Network"));
    lv_obj_add_event_cb(s_wifi_btn, on_wifi_open, LV_EVENT_CLICKED, NULL);
    build_wifi_screens();
    if (lx_bt_supported()) {
        s_bt_btn = lv_button_create(s_settings);
        lv_obj_set_pos(s_bt_btn, 24 + 2 * (bw + 10), 278);
        lv_obj_set_size(s_bt_btn, bw, 52);
        lv_obj_set_style_bg_color(s_bt_btn, C_BLUE, 0);
        lv_obj_set_style_outline_width(s_bt_btn, 3, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_color(s_bt_btn, C_ACCENT, LV_STATE_FOCUSED);
        lv_obj_set_style_outline_pad(s_bt_btn, 3, LV_STATE_FOCUSED);
        lv_obj_center(label(s_bt_btn, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_BLUETOOTH " Bluetooth"));
        lv_obj_add_event_cb(s_bt_btn, on_bt_open, LV_EVENT_CLICKED, NULL);
        build_bt_screen();
    }
    s_update_btn = lv_button_create(s_settings);
    lv_obj_set_pos(s_update_btn, 24 + (nb - 1) * (bw + 10), 278);
    lv_obj_set_size(s_update_btn, bw, 52);
    lv_obj_set_style_bg_color(s_update_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_update_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_update_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_update_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_update_btn, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_DOWNLOAD " Update"));
    lv_obj_add_event_cb(s_update_btn, on_upd_check, LV_EVENT_CLICKED, NULL);
    s_upd_dot = red_dot(s_update_btn, 16);

    lv_obj_t *info = panel(s_settings, 24, 336, 752 + s_dx, 136 + s_dy, 14);
    s_info = label(info, &lv_font_montserrat_14, C_DIM, "");
    lv_obj_set_pos(s_info, 18, 10);
    lv_obj_set_style_text_line_space(s_info, 6, 0);
    s_eject_btn = lv_button_create(info);
    lv_obj_set_size(s_eject_btn, 150, 40);
    lv_obj_align(s_eject_btn, LV_ALIGN_TOP_RIGHT, -10, 8);
    lv_obj_set_style_bg_color(s_eject_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_eject_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_eject_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_eject_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_eject_btn, &lv_font_montserrat_16, C_TEXT, LV_SYMBOL_EJECT " Eject USB media"));
    lv_obj_add_event_cb(s_eject_btn, on_eject_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_eject_btn, LV_OBJ_FLAG_HIDDEN);
    s_setup_btn = lv_button_create(info);
    lv_obj_set_size(s_setup_btn, 150, 40);
    lv_obj_align(s_setup_btn, LV_ALIGN_BOTTOM_RIGHT, -10, -8);
    lv_obj_set_style_bg_color(s_setup_btn, C_BLUE, 0);
    lv_obj_set_style_outline_width(s_setup_btn, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(s_setup_btn, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(s_setup_btn, 3, LV_STATE_FOCUSED);
    lv_obj_center(label(s_setup_btn, &lv_font_montserrat_16, C_TEXT, LV_SYMBOL_SETTINGS " Run setup"));
    lv_obj_add_event_cb(s_setup_btn, on_setup_click, LV_EVENT_CLICKED, NULL);
    apply_settings();
}

static void usb_floppy_capacity(uint64_t bytes, char *out, size_t cap)
{
    const char *known = bytes == 1474560ULL ? "1.44 MB" :
                        bytes == 737280ULL ? "720 KB" :
                        bytes == 1228800ULL ? "1.2 MB" :
                        bytes == 2949120ULL ? "2.88 MB" : NULL;
    if (known) snprintf(out, cap, "%s", known);
    else if (bytes < 1000000ULL) snprintf(out, cap, "%.0f KB", bytes / 1000.0);
    else snprintf(out, cap, "%.2f MB", bytes / 1e6);
}

static void refresh_info(void)
{
    const bsp_info_t *b = bsp_info();
    uint64_t total = 0, free_b = 0;
    bool card = !s_sd_busy && bsp_sdcard_mounted() && esp_vfs_fat_info("/sd", &total, &free_b) == ESP_OK;
    char buf[512], batt[48] = "", sdl[64];
    int mv = home_battery_mv();
    bsp_power_t pw;
    if (bsp_power_read(&pw) == ESP_OK)                     /* the whole pack and its current */
        snprintf(batt, sizeof(batt), "   Battery %.2f V %+d mA", pw.pack_mv / 1000.0, pw.ma);
    else if (mv >= 0) snprintf(batt, sizeof(batt), "   Battery pin %.2f V", mv / 1000.0);   /* -1: none */
    /* the SD bus width: "(1-bit, 4-bit failed)" = the card was moved to 1 bit (D1-D3 contact) */
    char bus[32] = "";
    int bits = ff_sdmmc_bus_width();
    if (bits && card) snprintf(bus, sizeof(bus), "  (%d-bit%s)", bits, ff_sdmmc_bus_fell_back() ? ", 4-bit failed" : "");
    if (card) snprintf(sdl, sizeof(sdl), "%.1f GB free of %.1f GB", free_b / 1e9, total / 1e9);
    else snprintf(sdl, sizeof(sdl), "not mounted");
    char touch[56] = "", t[40];        /* the touch controller's own resolution tells panel batches apart */
    if (bsp_touch_describe(t, sizeof(t))) snprintf(touch, sizeof(touch), ",  touch %s", t);
    snprintf(buf, sizeof(buf),
             "Board         %s%s\n"
             "Launcher      v%s   (app ABI %s, ESP-IDF %s)\n"
             "Memory        %u KB internal free,  %u KB PSRAM free\n"
             "SD card       %s,  %d apps%s%s\n"
             "Input         %s",
             b->name, touch, LX_LAUNCHER_VERSION, LX_ABI_STRING, esp_get_idf_version(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             sdl, s_ninstalled, bus, batt, "");
    size_t n = strlen(buf);
    lx_input_describe(buf + n, sizeof(buf) - n);
    if (!buf[n]) snprintf(buf + n, sizeof(buf) - n, "no gamepad or keyboard");
    lx_usbdisk_info_t usb;
    lx_usbdisk_info(&usb);
    char floppy_size[20];
    usb_floppy_capacity(usb.device_bytes, floppy_size, sizeof(floppy_size));
    n = strlen(buf);
    if (usb.media_type == LX_USBDISK_MEDIA_CDROM)
        snprintf(buf + n, sizeof(buf) - n, "\nUSB media     CD-ROM, %.0f MB, read-only",
                 usb.device_bytes / 1e6);
    else if (usb.media_type == LX_USBDISK_MEDIA_DVDROM)
        snprintf(buf + n, sizeof(buf) - n, "\nUSB media     DVD-ROM, %.1f GB, read-only",
                 usb.device_bytes / 1e9);
    else if (usb.media_type == LX_USBDISK_MEDIA_FLOPPY)
        snprintf(buf + n, sizeof(buf) - n, "\nUSB media     Floppy, %s%s",
                 floppy_size, usb.mounted ? "" : ", not mounted");
    else if (usb.mounted)
        snprintf(buf + n, sizeof(buf) - n, "\nUSB drive     %s%s%.1f GB free of %.1f GB,  %s speed",
                 usb.label[0] ? usb.label : usb.product, usb.label[0] || usb.product[0] ? ",  " : "",
                 usb.free_bytes / 1e9, usb.total_bytes / 1e9, usb.high_speed ? "high" : "full");
    else if (usb.present)
        snprintf(buf + n, sizeof(buf) - n, "\nUSB disk      %s, %.1f GB: %s",
                 usb.product[0] ? usb.product : "removable media", usb.device_bytes / 1e9,
                 usb.error ? usb.error : "mounting");
    unsigned usb_count = lx_usbdisk_count();
    if (usb_count > 1) {
        n = strlen(buf);
        snprintf(buf + n, sizeof(buf) - n, "\nUSB media     %u devices connected; browse in Files", usb_count);
    }
    lv_label_set_text(s_info, buf);
    bool eject_hidden = usb_count == 0;
    if (eject_hidden != lv_obj_has_flag(s_eject_btn, LV_OBJ_FLAG_HIDDEN)) {     /* only when it changes */
        if (!eject_hidden) lv_obj_remove_flag(s_eject_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_eject_btn, LV_OBJ_FLAG_HIDDEN);
        if (lv_screen_active() == s_settings && !upd_box_open() && !s_sd_box) settings_focus_list();   /* not under a dialog */
    }
}

static void on_eject_click(lv_event_t *ev)
{
    esp_err_t e = lx_usbdisk_eject();
    refresh_info();
    upd_message(LV_SYMBOL_EJECT "  USB media",
                e == ESP_OK ? "USB media can be removed now." : "A USB drive did not answer; it may still be busy.");
}

/* ── SD card: unmount / mount, and Shut down (Settings, top right) ─────────
 * Unmount: the web file manager stops, the card is unmounted (FatFS writes through: no open file, nothing
 * left to write) and its power goes off. Then "Wait for a card" (take it out, put it or another in: mounted
 * again, back to normal) or "Back to launcher" (no card; the button says Mount SD). Mounting runs on a task
 * (a missing card takes seconds to fail); while it does, the UI leaves /sd alone (s_sd_busy). */

enum { SDJ_NONE, SDJ_MOUNT, SDJ_WAIT };
static volatile int s_sd_job;            /* running task: SDJ_MOUNT once, SDJ_WAIT until a card is in */
static volatile bool s_sd_cancel, s_sd_done;
static volatile esp_err_t s_sd_result;
static lv_timer_t *s_sd_timer;

static void sd_btn_show(void)
{
    if (!s_sd_btn_text) return;
    lv_label_set_text(s_sd_btn_text, bsp_sdcard_mounted() ? LV_SYMBOL_EJECT " Unmount SD" : LV_SYMBOL_SD_CARD " Mount SD");
}

static void sd_task(void *arg)
{
    if (s_sd_job == SDJ_MOUNT) {
        s_sd_result = bsp_sdcard_mount("/sd");
    } else {
        /* the card has to be seen out before one counts as put in: until then a card found is still the old one */
        bool seen_out = false;
        s_sd_result = ESP_ERR_TIMEOUT;
        while (!s_sd_cancel) {
            esp_err_t e = bsp_sdcard_mount("/sd");
            if (e == ESP_OK && seen_out) { s_sd_result = ESP_OK; break; }
            if (e == ESP_OK) bsp_sdcard_unmount();
            else seen_out = true;
            for (int i = 0; i < 10 && !s_sd_cancel; i++) vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    s_sd_done = true;
    vTaskDelete(NULL);
}

static void sd_start(int job)
{
    s_sd_job = job;
    s_sd_cancel = s_sd_done = false;
    s_sd_busy = true;
    if (xTaskCreatePinnedToCore(sd_task, "lx_sdmount", 6144, NULL, 3, NULL, 0) != pdPASS) {
        s_sd_result = ESP_ERR_NO_MEM;
        s_sd_done = true;
    }
}

static void sd_box_close(void)
{
    if (s_sd_box) lv_msgbox_close(s_sd_box);
    s_sd_box = s_sd_box_text = NULL;
    s_focused = NULL;
    sd_btn_show();
    if (lv_screen_active() == s_settings) {
        show_settings();
        focus_set(s_sd_btn);
    }
}

/* box with up to two buttons; the first is focused */
static void sd_box(const char *title, const char *text, const char *b1, lv_event_cb_t cb1, const char *b2, lv_event_cb_t cb2)
{
    if (s_sd_box) lv_msgbox_close(s_sd_box);
    s_sd_box = lv_msgbox_create(NULL);
    lv_msgbox_add_title(s_sd_box, title);
    s_sd_box_text = lv_msgbox_add_text(s_sd_box, text);
    lv_obj_set_width(s_sd_box, 560);
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    focus_clear_list();
    lv_obj_t *f = NULL;
    if (b1) { f = lv_msgbox_add_footer_button(s_sd_box, b1); lv_obj_add_event_cb(f, cb1, LV_EVENT_CLICKED, NULL); focus_add(f); }
    if (b2) { lv_obj_t *o = lv_msgbox_add_footer_button(s_sd_box, b2); lv_obj_add_event_cb(o, cb2, LV_EVENT_CLICKED, NULL); focus_add(o); }
    if (f) focus_set(f);
}

static void on_sd_box_ok(lv_event_t *ev) { sd_box_close(); }

static void on_sd_back(lv_event_t *ev)          /* Back to launcher: no card */
{
    if (s_sd_job == SDJ_WAIT && !s_sd_done) {
        s_sd_cancel = true;                     /* the timer closes the box once the task has stopped */
        lv_label_set_text(s_sd_box_text, "Stopping...");
        return;
    }
    sd_box_close();
}

static void sd_tick(lv_timer_t *t)
{
    if (!s_sd_done) return;
    lv_timer_delete(s_sd_timer);
    s_sd_timer = NULL;
    int job = s_sd_job;
    s_sd_job = SDJ_NONE;
    s_sd_busy = false;
    refresh_info();
    sd_btn_show();
    if (s_sd_result == ESP_OK) {
        ESP_LOGI(TAG, "SD card mounted again");
        s_web_seen = files_changed() + 1;       /* rescan the apps when home shows (another card, maybe) */
        sd_box(LV_SYMBOL_SD_CARD "  SD card", "The SD card is mounted.", "OK", on_sd_box_ok, NULL, NULL);
    } else if (job == SDJ_WAIT && s_sd_cancel) {
        sd_box_close();                         /* Back to launcher */
    } else {
        sd_box(LV_SYMBOL_WARNING "  SD card", "No SD card found. Check that it is in all the way.",
               "OK", on_sd_box_ok, NULL, NULL);
    }
}

static void sd_job_ui(int job)
{
    sd_start(job);
    s_sd_timer = lv_timer_create(sd_tick, 200, NULL);
}

static void on_sd_wait(lv_event_t *ev)
{
    sd_box(LV_SYMBOL_SD_CARD "  SD card", "Waiting for the SD card...\nTake it out and put it (or another one) in.",
           "Back to launcher", on_sd_back, NULL, NULL);
    sd_job_ui(SDJ_WAIT);
}

/* everything that may write to /sd stops; true when the card is unmounted */
static bool sd_unmount_now(void)
{
    if (lx_web_running()) lx_web_stop();
    esp_err_t e = bsp_sdcard_unmount();
    s_web_seen = files_changed() + 1;           /* no apps on home until a card is back */
    refresh_info();
    sd_btn_show();
    return e == ESP_OK && !bsp_sdcard_mounted();
}

static void on_sdmount_click(lv_event_t *ev)
{
    if (s_sd_job != SDJ_NONE) return;
    if (!bsp_sdcard_mounted()) {
        sd_box(LV_SYMBOL_SD_CARD "  SD card", "Mounting the SD card...", NULL, NULL, NULL, NULL);
        sd_job_ui(SDJ_MOUNT);
        return;
    }
    if (!sd_unmount_now()) {
        sd_box(LV_SYMBOL_WARNING "  SD card", "The SD card could not be unmounted.", "OK", on_sd_box_ok, NULL, NULL);
        return;
    }
    sd_box(LV_SYMBOL_SD_CARD "  SD card", "The SD card can be removed now.",
           "Wait for a card", on_sd_wait, "Back to launcher", on_sd_back);
}

static void on_usb_storage_go(lv_event_t *ev)
{
    if (s_sd_job != SDJ_NONE || store_installing() || !bsp_sdcard_mounted() ||
        !lx_devlink_prepare_storage_restart()) {
        sd_box(LV_SYMBOL_WARNING "  USB SD", "SD is busy or missing. Finish file transfers and try again.",
               "OK", on_sd_box_ok, NULL, NULL);
        return;
    }
    if (lx_web_running()) lx_web_stop();
    lx_usbdisk_info_t usb;
    lx_usbdisk_info(&usb);
    if (usb.mounted && lx_usbdisk_eject() != ESP_OK) {
        /* DevLink is frozen; restart normally rather than leave it unusable. */
        esp_restart();
    }
    if (!sd_unmount_now()) {
        ESP_LOGE(TAG, "USB SD: cannot unmount the card; restarting normally");
        esp_restart();
    }
    usb_storage_request_restart();
}

static void on_usb_storage_click(lv_event_t *ev)
{
    if (s_sd_job != SDJ_NONE) return;
    sd_box(LV_SYMBOL_USB "  USB SD",
           "Restart in USB storage mode? Connect your PC to the usual DevLink USB port. "
           "Finish any file transfers first. Eject the drive on the PC before returning.",
           "Cancel", on_sd_box_ok, "Start", on_usb_storage_go);
}

/* Shut down: drives closed, then the board cuts its power (Tab5 on battery) or the user does */
static lv_obj_t *s_off_scr;

static void on_off_restart(lv_event_t *ev) { esp_restart(); }

static void off_tick(lv_timer_t *t)
{
    static bool dark;
    uint32_t idle = lv_display_get_inactive_time(NULL);
    if (!dark && idle > 60000) { bsp_display_backlight(0); dark = true; }        /* screen off after a minute */
    else if (dark && idle < 1000) { bsp_display_backlight(s_brightness); dark = false; }
}

static void on_off_go(lv_event_t *ev)
{
    if (s_sd_box) lv_msgbox_close(s_sd_box);
    s_sd_box = s_sd_box_text = NULL;
    sd_box(LV_SYMBOL_POWER "  Shut down", "Closing the SD card and USB drive...", NULL, NULL, NULL, NULL);
    lv_refr_now(s_disp);
    lx_audio_master_volume(0);
    if (lx_web_running()) lx_web_stop();
    lx_usbdisk_info_t usb;
    lx_usbdisk_info(&usb);
    if (usb.mounted) lx_usbdisk_eject();
    bsp_sdcard_unmount();
    ESP_LOGI(TAG, "shut down: drives closed");
    lv_msgbox_close(s_sd_box);
    s_sd_box = s_sd_box_text = NULL;

    s_off_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_off_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_off_scr, lv_color_hex(0x000000), 0);
    lv_obj_t *t = label(s_off_scr, &lv_font_montserrat_28, C_TEXT, LV_SYMBOL_POWER "  Shutting down");
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -80);
    s_sd_box_text = label(s_off_scr, &lv_font_montserrat_20, C_DIM, "");
    lv_obj_set_style_text_align(s_sd_box_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_sd_box_text, LV_ALIGN_CENTER, 0, 0);
    lv_screen_load(s_off_scr);
    lv_refr_now(s_disp);

    esp_err_t e = bsp_power_off();              /* returns when the board can't, or runs from USB */
    ESP_LOGI(TAG, "shut down: power off %s", esp_err_to_name(e));
    lv_label_set_text(t, LV_SYMBOL_OK "  Safe to switch off");
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -80);
    lv_label_set_text(s_sd_box_text,
                      e == ESP_ERR_NOT_SUPPORTED
                          ? "The SD card and USB drive are closed.\nSwitch the board off now (a power button may need\na long press, about 10 s) or unplug it."
                          : "The SD card and USB drive are closed.\nThe board still has power (USB): unplug it.");
    lv_obj_align(s_sd_box_text, LV_ALIGN_CENTER, 0, 10);
    lv_obj_t *r = lv_button_create(s_off_scr);
    lv_obj_set_size(r, 200, 52);
    lv_obj_align(r, LV_ALIGN_CENTER, 0, 110);
    lv_obj_set_style_bg_color(r, C_BLUE, 0);
    lv_obj_set_style_outline_width(r, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(r, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_center(label(r, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_REFRESH " Restart"));
    lv_obj_add_event_cb(r, on_off_restart, LV_EVENT_CLICKED, NULL);
    focus_clear_list();
    focus_add(r);
    focus_set(r);
    s_sd_box_text = NULL;
    lv_timer_create(off_tick, 500, NULL);
}

static void on_off_click(lv_event_t *ev)
{
    if (s_sd_job != SDJ_NONE) return;
    sd_box(LV_SYMBOL_POWER "  Shut down", "Turn the board off? The SD card and USB drive are closed first.",
           "Cancel", on_sd_box_ok, "Shut down", on_off_go);
}

static void settings_focus_list(void)
{
    focus_clear_list();
    focus_add(s_back);
    focus_add(s_vol_slider);
    focus_add(s_bri_slider);
    focus_add(s_dev_switch);
    focus_add(s_auto_btn);
    if (s_bat_switch) focus_add(s_bat_switch);
    focus_add(s_map_btn);
    focus_add(s_wifi_btn);
    if (s_bt_btn) focus_add(s_bt_btn);
    focus_add(s_update_btn);
    if (!lv_obj_has_flag(s_eject_btn, LV_OBJ_FLAG_HIDDEN)) focus_add(s_eject_btn);
    focus_add(s_setup_btn);
    if (s_usb_storage_btn) focus_add(s_usb_storage_btn);
    focus_add(s_sd_btn);
    focus_add(s_off_btn);
}

static void show_settings(void)
{
    refresh_info();
    lv_screen_load(s_settings);
    settings_focus_list();
    for (int i = 0; i < s_nfocus; i++)      /* back from Wi-Fi or a dialog: no ring left on the old one */
        lv_obj_remove_state(s_focusable[i], LV_STATE_FOCUSED);
    focus_set(s_vol_slider);
}


/* App files changed from outside: web file manager or DevLink (papp_dev put/rm/mv) */
static uint32_t files_changed(void)
{
    return lx_web_changes() + lx_devlink_app_changes();
}

void show_home(void)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);    /* else it stays lit on Settings */
    lv_screen_load(s_home);
    if (store_take_changed() | (files_changed() != s_web_seen)) {
        s_web_seen = files_changed();
        scan_apps();
    }
    build_grid();
    s_focused = NULL;
    home_focus_list();
}

/* ── Folders ───────────────────────────────────────────────────────────── */

static lv_obj_t *s_menu_return;
static char s_target[160], s_target_name[32], s_target_id[32];   /* what the menu is about */
static bool s_name_move;                        /* move s_target into the folder being named */

static void menu_close(void)
{
    lv_msgbox_close(s_menu);
    s_menu = NULL;
    s_long_press = false;
    s_focused = s_menu_return;
    if (lv_screen_active() == s_wifi_scr) wifi_focus();
    else home_focus_list();
}

static void menu_open(const char *title, const char *text, int items)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    s_menu_return = s_focused;
    focus_clear_list();
    s_menu = lv_msgbox_create(NULL);
    lv_msgbox_add_title(s_menu, title);
    lv_obj_set_width(s_menu, 460);
    if (text) lv_msgbox_add_text(s_menu, text);
    if (items > 5) lv_obj_set_height(lv_msgbox_get_content(s_menu), 5 * 54);
}

static void on_menu_item(lv_event_t *ev);

static lv_obj_t *menu_add(const char *text, int act)
{
    lv_obj_t *b = lv_button_create(lv_msgbox_get_content(s_menu));
    lv_obj_set_size(b, lv_pct(100), 44);
    lv_obj_set_style_bg_color(b, C_BLUE, 0);
    lv_obj_set_style_outline_width(b, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(b, C_ACCENT, LV_STATE_FOCUSED);
    lv_obj_center(label(b, &lv_font_montserrat_20, C_TEXT, text));
    lv_obj_add_event_cb(b, on_menu_item, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    focus_add(b);
    if (s_nfocus == 1) focus_set(b);
    return b;
}

/* The password can't be read back, so forgetting a network has to be asked */
static void on_wifi_forget(lv_event_t *ev)
{
    char title[64];
    snprintf(title, sizeof(title), "Forget %s?", lx_net_ssid()[0] ? lx_net_ssid() : "this network");
    menu_open(title, "You will need its password to join again.", 2);
    menu_add("Cancel", ACT_CLOSE);
    menu_add("Forget", ACT_FORGET);
}

static void folder_message(const char *title, const char *text)
{
    menu_open(title, text, 1);
    menu_add("OK", ACT_CLOSE);
}

static void folder_enter(const char *name)
{
    snprintf(s_folder, sizeof(s_folder), "%s", name);
    home_show(NULL);
}

static void folder_leave(void)
{
    char path[64];
    snprintf(path, sizeof(path), APPS_DIR "/%s", s_folder);
    s_folder[0] = 0;
    home_show(path);
}

/* ── Search: every app on the card, in any folder, by a part of its name ──
 * Opened from the pill in the Applications row, or by typing a letter on a USB
 * keyboard on the home screen. The list follows the text; Enter starts the
 * focused (or first) result. */

static lv_obj_t *s_find_scr, *s_find_text, *s_find_grid, *s_find_note, *s_find_back, *s_find_none;

static bool name_has(const char *name, const char *q)
{
    size_t n = strlen(q);
    if (!n) return true;
    for (const char *p = name; *p; p++)
        if (!strncasecmp(p, q, n)) return true;
    return false;
}

static void find_update(void)
{
    if (!s_find_scr) return;
    const char *q = lv_textarea_get_text(s_find_text);
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    focus_clear_list();
    lv_obj_clean(s_find_grid);
    int n = 0;
    for (int i = -1; i < s_napps; i++) {
        app_entry_t *e = i < 0 ? &s_store_tile : &s_apps[i];
        if (e->is_folder || !name_has(e->name, q) || (s_find_pick && e == &s_store_tile)) continue;
        focus_add(app_tile(s_find_grid, e, false));
        n++;
    }
    if (s_find_pick) lv_label_set_text(s_find_note, "");
    else if (!q[0]) lv_label_set_text_fmt(s_find_note, "%d apps", n);
    else if (n) lv_label_set_text_fmt(s_find_note, "%d found", n);
    else lv_label_set_text(s_find_note, "No app matches");
    focus_add(s_find_back);
    if (s_find_pick) focus_add(s_find_none);
    lv_obj_scroll_to_y(s_find_grid, 0, LV_ANIM_OFF);
    focus_set(n ? s_focusable[0] : NULL);           /* Enter starts the first one */
}

static void find_close(void)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    if (s_find_pick) {                              /* choosing the app for boot: back to Settings */
        s_find_pick = false;
        s_focused = NULL;
        show_settings();
        focus_set(s_auto_btn);
        return;
    }
    lv_screen_load(s_home);
    s_focused = s_find_btn;                         /* home_focus_list keeps it */
    home_focus_list();
}

/* Enter / the keyboard's OK: the focused result, else the first */
static void find_go(void)
{
    if (s_focused && (s_focused == s_find_none || s_focused == s_find_back)) {   /* a header button */
        lv_obj_send_event(s_focused, LV_EVENT_CLICKED, NULL);
        return;
    }
    lv_obj_t *t = s_focused && lv_obj_get_parent(s_focused) == s_find_grid ? s_focused
                : lv_obj_get_child_count(s_find_grid) ? lv_obj_get_child(s_find_grid, 0) : NULL;
    if (t) lv_obj_send_event(t, LV_EVENT_CLICKED, NULL);
}

static void on_find_changed(lv_event_t *ev) { find_update(); }
static void on_find_none(lv_event_t *ev)    { autostart_pick(""); }
static void on_find_back(lv_event_t *ev)    { find_close(); }

static void on_find_text_pressed(lv_event_t *ev)
{
    /* Keep the caret visibly active when touch or a mouse places it in the query. */
    lv_obj_add_state(s_find_text, LV_STATE_FOCUSED);
}

static void on_find_key(lv_event_t *ev)
{
    if (lv_event_get_code(ev) == LV_EVENT_READY) find_go();
    else find_close();
}

static void build_find(void)
{
    int h = 480 + s_dy;
    int rows = 1 + (s_dy + 40) / 134;               /* result rows: more on a taller screen */
    int grid_h = rows * 134 + 8;
    s_find_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_find_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_find_scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s_find_scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s_find_scr, LV_GRAD_DIR_VER, 0);
    s_find_back = wifi_button(s_find_scr, 16, 12, 56, LV_SYMBOL_LEFT, on_find_back);
    s_find_text = lv_textarea_create(s_find_scr);
    lv_obj_set_pos(s_find_text, 88, 8);
    lv_obj_set_size(s_find_text, 540 + s_dx, 52);
    lv_textarea_set_one_line(s_find_text, true);
    lv_textarea_set_max_length(s_find_text, 31);
    lv_textarea_set_placeholder_text(s_find_text, "Search apps");
    lv_obj_set_style_text_font(s_find_text, &lv_font_montserrat_24, 0);
    lv_textarea_set_cursor_click_pos(s_find_text, true);
    lv_obj_set_style_border_color(s_find_text, lv_color_hex(0x000000), LV_PART_CURSOR);
    /* The active textarea theme has a more specific cursor style selector. */
    lv_obj_set_style_border_color(s_find_text, lv_color_hex(0x000000), LV_PART_CURSOR | LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(s_find_text, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(s_find_text, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_pad_left(s_find_text, -1, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(s_find_text, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(s_find_text, 500, LV_PART_CURSOR);
    lv_obj_add_event_cb(s_find_text, on_find_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_find_text, on_find_text_pressed, LV_EVENT_PRESSED, NULL);
    s_find_note = label(s_find_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_obj_set_pos(s_find_note, 644 + s_dx, 24);
    s_find_none = wifi_button(s_find_scr, 640 + s_dx, 8, 148, "None", on_find_none);   /* pick mode only */
    lv_obj_add_flag(s_find_none, LV_OBJ_FLAG_HIDDEN);
    s_find_grid = lv_obj_create(s_find_scr);
    lv_obj_remove_style_all(s_find_grid);
    lv_obj_set_pos(s_find_grid, 10, 66);
    lv_obj_set_size(s_find_grid, 780 + s_dx, grid_h);
    lv_obj_set_flex_flow(s_find_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_all(s_find_grid, 6, 0);
    lv_obj_set_style_pad_column(s_find_grid, 4, 0);
    lv_obj_set_style_pad_row(s_find_grid, 6, 0);
    lv_obj_set_scroll_dir(s_find_grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_find_grid, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_t *kb = s_find_kb = lv_keyboard_create(s_find_scr);
    lv_obj_set_size(kb, 800 + s_dx, h - 66 - grid_h);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_28, LV_PART_ITEMS);
    lv_keyboard_set_textarea(kb, s_find_text);
    kb_shape(kb);
    lv_obj_add_event_cb(kb, on_find_key, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, on_find_key, LV_EVENT_CANCEL, NULL);
}

static void find_open(const char *text)
{
    if (!s_find_scr) build_find();
    if (s_find_pick) lv_obj_remove_flag(s_find_none, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_find_none, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_placeholder_text(s_find_text, s_find_pick ? "App to start at boot" : "Search apps");
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    s_focused = NULL;
    lv_textarea_set_text(s_find_text, text);
    lv_obj_add_state(s_find_text, LV_STATE_FOCUSED);
    lv_screen_load(s_find_scr);
    find_update();
}

static void on_find_click(lv_event_t *ev)   { find_open(""); }

static void name_open(const char *title, const char *text, int mode)
{
    s_pw_mode = mode;
    lv_label_set_text(s_pw_title, title);
    lv_textarea_set_password_mode(s_pw_text, false);
    lv_textarea_set_max_length(s_pw_text, MAX_NAME);
    lv_textarea_set_text(s_pw_text, text);
    lv_screen_load(s_pw_scr);
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    focus_clear_list();
}

static void on_sd_click(lv_event_t *ev)
{
    if (s_files_app[0]) snprintf(s_launch, sizeof(s_launch), "%s", s_files_app);
    else folder_message("Files is not installed", "Copy the Files app to /sd/apps/files/files.papp.");
}

static void on_count_click(lv_event_t *ev)
{
    if (s_folder[0]) {
        folder_leave();
        return;
    }
    s_name_move = false;
    name_open("Name of the new folder", "New folder", PW_NEW_FOLDER);
}

/* Moves the app's directory into a folder ("" = the main page) */
static void move_app(const char *path, const char *folder)
{
    char dir[160], dst[160];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    *slash = 0;
    const char *base = strrchr(dir, '/') + 1;
    if (folder[0]) snprintf(dst, sizeof(dst), APPS_DIR "/%s/%s", folder, base);
    else snprintf(dst, sizeof(dst), APPS_DIR "/%s", base);
    struct stat st;
    bool ok = stat(dst, &st) != 0 && rename(dir, dst) == 0;
    if (ok) autostart_moved(dir, dst);
    home_view(NULL);
    if (!ok) folder_message("Cannot move the app", "An app with the same directory name is already there.");
}

/* Only the empty folder goes: its apps return to the main page, and anything
 * else in it is kept (the folder stays) */
static void folder_delete(const char *name)
{
    char dir[64], src[128], dst[128];
    snprintf(dir, sizeof(dir), APPS_DIR "/%s", name);
    for (;;) {
        DIR *d = opendir(dir);
        if (!d) break;
        struct dirent *de;
        src[0] = 0;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.' || de->d_type != DT_DIR) continue;
            snprintf(src, sizeof(src), "%s/%s", dir, de->d_name);
            snprintf(dst, sizeof(dst), APPS_DIR "/%s", de->d_name);
            break;
        }
        closedir(d);                            /* never rename during readdir */
        if (!src[0]) break;
        struct stat st;
        if (stat(dst, &st) == 0 || rename(src, dst) != 0) {
            home_view(dir);
            folder_message("Cannot delete the folder", "An app inside has the same directory name as one on the main page.");
            return;
        }
    }
    snprintf(src, sizeof(src), "%s/icon.png", dir);   /* the folder's own icon goes with it */
    remove(src);
    bool ok = rmdir(dir) == 0;
    home_view(NULL);
    if (!ok) folder_message("Folder kept", "Its apps are back on the main page, but it still holds other files. Use the Files app to see them.");
}

static void folder_name_done(const char *text)
{
    char name[MAX_NAME + 1], path[64];
    while (*text == ' ') text++;
    snprintf(name, sizeof(name), "%s", text);
    for (size_t n = strlen(name); n && name[n - 1] == ' '; n--) name[n - 1] = 0;
    size_t n = strlen(name);
    if (!n || name[0] == '.' || name[n - 1] == '.' || strpbrk(name, "/\\:*?\"<>|")) {
        folder_message("Cannot use this name", "A name can't be empty, start or end with a dot, or use / \\ : * ? \" < > |");
        return;
    }
    snprintf(path, sizeof(path), APPS_DIR "/%s", name);
    bool same = s_pw_mode == PW_RENAME && strcasecmp(name, s_target_name) == 0;
    struct stat st;
    if (!same && stat(path, &st) == 0) {
        folder_message("Cannot use this name", "A folder or app directory already has this name.");
        return;
    }
    if (s_pw_mode == PW_RENAME) {
        if (rename(s_target, path) != 0) folder_message("Cannot rename", "The SD card refused the new name.");
        else home_view(path);
    } else if (mkdir(path, 0775) != 0) {
        folder_message("Cannot create the folder", "The SD card refused it.");
    } else if (s_name_move) {
        move_app(s_target, name);
    } else {
        home_view(path);
    }
}

static void tile_menu(const app_entry_t *e)
{
    if (!e || e == &s_store_tile) return;
    snprintf(s_target, sizeof(s_target), "%s", e->path);
    snprintf(s_target_name, sizeof(s_target_name), "%s", e->name);
    snprintf(s_target_id, sizeof(s_target_id), "%s", e->id);
    if (e->is_folder) {
        menu_open(e->name, NULL, 4);
        menu_add("Open", ACT_OPEN);
        menu_add("Rename", ACT_RENAME);
        menu_add("Delete", ACT_DELETE);
    } else {
        char ver[32];
        snprintf(ver, sizeof(ver), "Version %s", e->version[0] ? e->version : "unknown");
        char dir[160];
        bool removable = store_app_dir(e->path, dir, sizeof(dir));
        menu_open(e->name, ver, 4 + removable);
        menu_add(LV_SYMBOL_DOWNLOAD " Open in Store", ACT_STORE_OPEN);
        menu_add("Move to folder", ACT_PICK);
        if (s_folder[0]) menu_add("Move to main page", ACT_OUT);
        if (removable) lv_obj_set_style_bg_color(menu_add(LV_SYMBOL_TRASH " Remove", ACT_REMOVE), C_RED, 0);
    }
    menu_add("Cancel", ACT_CLOSE);
}

static void on_menu_item(lv_event_t *ev)
{
    int act = (int)(intptr_t)lv_event_get_user_data(ev);
    menu_close();
    switch (act) {
    case ACT_CLOSE: break;
    case ACT_OPEN: folder_enter(s_target_name); break;
    case ACT_RENAME: name_open("New name of the folder", s_target_name, PW_RENAME); break;
    case ACT_DELETE:
        menu_open("Delete this folder?", "Its apps go back to the main page. No app is deleted.", 2);
        menu_add("Cancel", ACT_CLOSE);
        menu_add("Delete", ACT_DELETE_YES);
        break;
    case ACT_DELETE_YES: folder_delete(s_target_name); break;
    case ACT_REMOVE: {                          /* asked first: Cancel is focused */
        char dir[160], title[64], text[280];
        if (!store_app_dir(s_target, dir, sizeof(dir))) break;
        snprintf(title, sizeof(title), "Remove %s?", s_target_name);
        snprintf(text, sizeof(text), "This deletes %s and everything in it.\n"
                 "ROMs and saves kept elsewhere on the card stay.", dir);
        menu_open(title, text, 2);
        menu_add("Cancel", ACT_CLOSE);
        lv_obj_set_style_bg_color(menu_add(LV_SYMBOL_TRASH " Remove", ACT_REMOVE_YES), C_RED, 0);
        break;
    }
    case ACT_REMOVE_YES: {
        int r = store_remove_app(s_target);
        if (r >= 0) {
            store_take_changed();               /* scanned here */
            refresh_home();
        }
        if (r < 0) folder_message("Cannot remove the app", "An app is being installed. Try again when it is done.");
        else if (r == 0) folder_message("Some files are left", "Some of its files could not be removed. Use the Files app to see what is left.");
        break;
    }
    case ACT_PICK: {
        int n = 2;
        for (int i = 0; i < s_napps; i++) n += s_apps[i].is_folder;
        menu_open("Move to folder", NULL, n);
        for (int i = 0; i < s_napps; i++)
            if (s_apps[i].is_folder && strcmp(s_apps[i].name, s_folder) != 0)
                menu_add(s_apps[i].name, ACT_TO_FOLDER + i);
        menu_add(LV_SYMBOL_PLUS " New folder", ACT_NEW_MOVE);
        menu_add("Cancel", ACT_CLOSE);
        break;
    }
    case ACT_OUT: move_app(s_target, ""); break;
    case ACT_FORGET: lx_net_forget(); break;
    case ACT_WHEEL_ROT:
    case ACT_WHEEL_SPRING:
        wheel_step(act == ACT_WHEEL_ROT);
        wheel_menu();
        break;
    case ACT_WHEEL_MAP: map_begin(); break;
    case ACT_WHEEL_DONE: show_settings(); break;
    case ACT_STORE_OPEN: store_open(s_target_id[0] ? s_target_id : s_target_name); break;
    case ACT_NEW_MOVE:
        s_name_move = true;
        name_open("Name of the new folder", "New folder", PW_NEW_FOLDER);
        break;
    default: move_app(s_target, s_apps[act - ACT_TO_FOLDER].name); break;
    }
}

/* ── Periodic updates: clock, SD, system bar ───────────────────────────── */

#define BAT_MV_EMPTY 3300               /* the reference's curve */
#define BAT_MV_FULL  3900
#define BAT_MV_MIN   2800               /* outside this: no cell fitted */
#define BAT_MV_MAX   4500

static void update_status(lv_timer_t *t)
{
    static int tick;
    char buf[96];
    time_t now = time(NULL);
    if (now > 1700000000) {                     /* set (by DevLink, later RTC / NTP) */
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(buf, sizeof(buf), "%H:%M", &tm);
        lv_label_set_text(s_clock, buf);
        strftime(buf, sizeof(buf), "%a, %d %b %Y", &tm);
        lv_label_set_text(s_date, buf);
    } else {
        lv_label_set_text(s_clock, "--:--");
        lv_label_set_text(s_date, "Clock not set");
    }

    static uint32_t usb_gen;                                   /* a USB drive came or went: now */
    if (lx_usbdisk_generation() != usb_gen) {
        usb_gen = lx_usbdisk_generation();
        tick = 0;
        if (lv_screen_active() == s_home) refresh_home();
    }
    if (tick++ % 10 == 0) {
        uint64_t total = 0, free_b = 0;
        static bool had_card = true;
        bool card = !s_sd_busy && bsp_sdcard_mounted();
        if (card != had_card && lv_screen_active() == s_home) refresh_home();    /* inserted after boot / unmounted */
        had_card = card;
        if (!s_sd_busy && card && esp_vfs_fat_info("/sd", &total, &free_b) == ESP_OK) {
            snprintf(buf, sizeof(buf), "%.1f GB free", free_b / 1e9);
            lv_label_set_text(s_sd_free, buf);
        } else {
            lv_label_set_text(s_sd_free, "not mounted");
        }
        snprintf(buf, sizeof(buf), "%d app%s installed", s_ninstalled, s_ninstalled == 1 ? "" : "s");
        lv_color_t col = C_DIM;
        lx_usbdisk_info_t usb;                                 /* a USB drive: its line instead */
        lx_usbdisk_info(&usb);
        char floppy_size[20];
        usb_floppy_capacity(usb.device_bytes, floppy_size, sizeof(floppy_size));
        if (usb.media_type == LX_USBDISK_MEDIA_CDROM) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_USB " CD-ROM %.0f MB", usb.device_bytes / 1e6);
            col = C_ORANGE;
        } else if (usb.media_type == LX_USBDISK_MEDIA_DVDROM) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_USB " DVD-ROM %.1f GB", usb.device_bytes / 1e9);
            col = C_ORANGE;
        } else if (usb.media_type == LX_USBDISK_MEDIA_FLOPPY) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_USB " Floppy %s", floppy_size);
            col = C_ORANGE;
        } else if (usb.mounted) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_USB " %.1f GB free", usb.free_bytes / 1e9);
            col = C_GREEN;
        } else if (usb.present && usb.error) {
            snprintf(buf, sizeof(buf), LV_SYMBOL_USB " %.1f GB: %s",
                     usb.device_bytes / 1e9, usb.error);
            col = C_ORANGE;
        }
        lv_label_set_text(s_sd_apps, buf);
        lv_obj_set_style_text_color(s_sd_apps, col, 0);
        int bits = card ? ff_sdmmc_bus_width() : 0;
        if (bits) snprintf(buf, sizeof(buf), "SD Card (%d-bit)", bits);
        else snprintf(buf, sizeof(buf), "SD Card");
        lv_label_set_text(s_sd_title, buf);
        lv_obj_set_style_text_color(s_sd_title, ff_sdmmc_bus_fell_back() ? C_ORANGE : C_TEXT, 0);
    }

    snprintf(buf, sizeof(buf), "%d MHz x2", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    lv_label_set_text(s_sys_cpu, buf);
    snprintf(buf, sizeof(buf), "SRAM %u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    lv_label_set_text(s_sys_sram, buf);
    snprintf(buf, sizeof(buf), "PSRAM %.1f MB", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0);
    lv_label_set_text(s_sys_psram, buf);
    float c;
    if (s_tsens && temperature_sensor_get_celsius(s_tsens, &c) == ESP_OK) {
        snprintf(buf, sizeof(buf), "Chip %.0f C", c);
        lv_label_set_text(s_sys_temp, buf);
    }
    int pads = 0;
    for (int i = 0; i < PAPP_MAX_PLAYERS; i++) {
        papp_gamepad_t g;
        pads += lx_input_gamepad(i, &g);
    }
    int bat = home_battery_mv();
    bsp_power_t pw;
    const bool measured = bsp_power_read(&pw) == ESP_OK;   /* a board that says when it charges (Tab5) */
    if (bat >= BAT_MV_MIN && bat <= BAT_MV_MAX) {           /* a cell is fitted */
        int pct = measured ? (bat - 3300) * 100 / (4150 - 3300)
                           : (bat - BAT_MV_EMPTY) * 100 / (BAT_MV_FULL - BAT_MV_EMPTY);
        pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
        const bool charging = measured ? pw.charging : bat > BAT_MV_FULL;
        const char *sym = charging ? LV_SYMBOL_CHARGE : pct > 75 ? LV_SYMBOL_BATTERY_FULL :
                          pct > 50 ? LV_SYMBOL_BATTERY_3 : pct > 25 ? LV_SYMBOL_BATTERY_2 :
                          pct > 8 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
        snprintf(buf, sizeof(buf), LV_SYMBOL_USB " %d pad%s   %s %d%%", pads, pads == 1 ? "" : "s", sym, pct);
    } else {
        snprintf(buf, sizeof(buf), LV_SYMBOL_USB " %d pad%s", pads, pads == 1 ? "" : "s");
    }
    if (lx_net_state() == LX_NET_CONNECTED) {
        size_t n = strlen(buf);
        snprintf(buf + n, sizeof(buf) - n, "   " LV_SYMBOL_WIFI);
    }
    /* Bluetooth speaker: icon + name while connected, and a few seconds' note in the state field
     * when it comes or goes (it connects by itself after boot) */
    static bool spk_was;
    static int64_t spk_note_until;
    lx_bt_spk_state_t spk = lx_bt_speaker_state();
    bool spk_on = spk == LX_BT_SPK_CONNECTED || spk == LX_BT_SPK_PLAYING;
    if (spk_on) {
        size_t n = strlen(buf);
        if (s_dx >= 100)                        /* the name fits on the wide screens */
            snprintf(buf + n, sizeof(buf) - n, "   " LV_SYMBOL_BLUETOOTH " %.14s", lx_bt_speaker_name());
        else
            snprintf(buf + n, sizeof(buf) - n, "   " LV_SYMBOL_BLUETOOTH LV_SYMBOL_AUDIO);
    }
    int64_t now_us = esp_timer_get_time();
    if (spk_on != spk_was) {
        spk_was = spk_on;
        char note[80];
        snprintf(note, sizeof(note), LV_SYMBOL_AUDIO " %.16s %s", lx_bt_speaker_name(),
                 spk_on ? "connected" : "disconnected");
        lv_label_set_text(s_sys_state, note);
        lv_obj_set_style_text_color(s_sys_state, spk_on ? C_ACCENT : C_DIM, 0);
        spk_note_until = now_us + 5000000;
    } else if (spk_note_until && now_us > spk_note_until) {
        spk_note_until = 0;
        lv_label_set_text(s_sys_state, LV_SYMBOL_OK " System ready");
        lv_obj_set_style_text_color(s_sys_state, C_GREEN, 0);
    }
    lv_label_set_text(s_sys_pads, buf);
    if (lv_screen_active() == s_settings && tick % 2 == 0) refresh_info();
}

/* After a crash reboot: say which app crashed (details: papp_dev.py crash) */
static void show_crash_notice(void)
{
    lx_app_crash_ctx_t c;
    if (!lx_app_last_crash(&c)) return;
    papp_manifest_t m;
    const char *name = lx_app_read_manifest(c.path, &m) == ESP_OK ? m.name : c.path;
    char text[256];
    snprintf(text, sizeof(text), "%s stopped with an error and the board restarted.\n"
             "Details for developers: papp_dev.py crash", name);
    lv_obj_t *mb = lv_msgbox_create(NULL);
    lv_msgbox_add_title(mb, LV_SYMBOL_WARNING "  App crashed");
    lv_msgbox_add_text(mb, text);
    lv_obj_t *ok = lv_msgbox_add_footer_button(mb, "OK");
    lv_obj_add_event_cb(ok, on_crash_ok, LV_EVENT_CLICKED, mb);
    lv_obj_set_width(mb, 520);
    s_crash_box = mb;
    s_crash_ok = ok;
    focus_set(ok);
}

/* ── Launcher update from the SD card ─────────────────────── */

#define CONFIRM_AFTER_US 10000000       /* a new version must survive this long */

static lv_obj_t *s_upd_box, *s_upd_text;
static volatile bool s_upd_go;

static bool upd_box_open(void) { return s_upd_box != NULL; }

static void upd_close(void)
{
    lv_msgbox_close(s_upd_box);
    s_upd_box = s_upd_text = NULL;
    s_focused = NULL;
    if (lv_screen_active() == s_settings) show_settings();
    else home_focus_list();
}

static bool s_upd_online;       /* following an online update */

static void on_upd_later(lv_event_t *ev)
{
    s_upd_online = false;
    upd_close();
}

static void upd_box(const char *text, bool ask);

static void on_upd_install(lv_event_t *ev)
{
    if (s_upd_online) {
        upd_close();                            /* no buttons while it downloads */
        upd_box("Downloading...", false);
        lx_update_online_download();
    } else {
        s_upd_go = true;
    }
}

static void upd_progress(int percent)
{
    char buf[48];
    snprintf(buf, sizeof(buf), "Installing... %d%%", percent);
    lv_label_set_text(s_upd_text, buf);
    lv_refr_now(s_disp);
}

static void upd_message(const char *title, const char *text)
{
    lv_obj_t *mb = lv_msgbox_create(NULL);
    lv_msgbox_add_title(mb, title);
    lv_msgbox_add_text(mb, text);
    lv_obj_t *ok = lv_msgbox_add_footer_button(mb, "OK");
    lv_obj_add_event_cb(ok, on_crash_ok, LV_EVENT_CLICKED, mb);
    lv_obj_set_width(mb, 520);
    s_crash_box = mb;
    s_crash_ok = ok;
    focus_set(ok);
}

static void upd_box(const char *text, bool ask)
{
    s_upd_box = lv_msgbox_create(NULL);
    lv_msgbox_add_title(s_upd_box, LV_SYMBOL_DOWNLOAD "  Launcher update");
    s_upd_text = lv_msgbox_add_text(s_upd_box, text);
    lv_obj_set_width(s_upd_box, 520);
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    focus_clear_list();
    if (!ask) return;
    lv_obj_t *yes = lv_msgbox_add_footer_button(s_upd_box, "Install");
    lv_obj_t *no = lv_msgbox_add_footer_button(s_upd_box, "Later");
    lv_obj_add_event_cb(yes, on_upd_install, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(no, on_upd_later, LV_EVENT_CLICKED, NULL);
    focus_add(yes);
    focus_add(no);
    focus_set(yes);
}

/* Wi-Fi chip (C6) firmware from the card: /sd/update/c6.bin, offered first by Settings > Update */
#define C6_FILE "/sd/update/c6.bin"
static bool s_c6_updating;

static void on_c6_install(lv_event_t *ev)
{
    lv_msgbox_close(s_upd_box);
    s_upd_box = lv_msgbox_create(NULL);         /* no buttons: it ends in a restart or an error */
    lv_msgbox_add_title(s_upd_box, LV_SYMBOL_WIFI "  Wi-Fi chip update");
    s_upd_text = lv_msgbox_add_text(s_upd_box, "Updating the Wi-Fi chip... 0%\nDon't turn the board off.");
    lv_obj_set_width(s_upd_box, 560);
    focus_clear_list();
    s_focused = NULL;
    s_c6_updating = true;
    lx_net_c6_update(C6_FILE);
}

static void c6_tick(void)
{
    static int last = -2;
    int p = lx_c6_update_percent();
    if (lx_c6_update_error()[0]) {
        s_c6_updating = false;
        last = -2;
        upd_close();
        upd_message(LV_SYMBOL_WARNING "  Wi-Fi chip update", lx_c6_update_error());
        return;
    }
    if (p == last || !s_upd_text) return;
    last = p;
    char buf[80];
    if (p >= 100) snprintf(buf, sizeof(buf), "Done. The board restarts in a few seconds.");
    else snprintf(buf, sizeof(buf), "Updating the Wi-Fi chip... %d%%\nDon't turn the board off.", p < 0 ? 0 : p);
    lv_label_set_text(s_upd_text, buf);
}

/* Install / Later for C6 firmware ver; Later is the default */
static void c6_ask(const char *ver, lv_event_cb_t on_yes)
{
    char text[200];
    const char *cur = lx_c6_version();
    snprintf(text, sizeof(text), "Update the Wi-Fi chip to firmware %s?\nNow: %s\nTakes about a minute, then the board restarts.",
             ver, cur[0] && cur[0] != '?' ? cur : "unknown");
    s_upd_box = lv_msgbox_create(NULL);
    lv_msgbox_add_title(s_upd_box, LV_SYMBOL_WIFI "  Wi-Fi chip update");
    s_upd_text = lv_msgbox_add_text(s_upd_box, text);
    lv_obj_t *yes = lv_msgbox_add_footer_button(s_upd_box, "Install");
    lv_obj_t *no = lv_msgbox_add_footer_button(s_upd_box, "Later");
    lv_obj_add_event_cb(yes, on_yes, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(no, on_upd_later, LV_EVENT_CLICKED, NULL);
    lv_obj_set_width(s_upd_box, 560);
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    focus_clear_list();
    focus_add(yes);
    focus_add(no);
    focus_set(no);                      /* a chip update is never the default */
}

/* true when it showed something about the card's C6 image */
static bool c6_offer(void)
{
    struct stat st;
    if (stat(C6_FILE, &st) != 0) return false;
    char ver[33], why[96], text[200];
    if (!lx_c6_update_supported()) {
        upd_message("Wi-Fi chip update", "This board can't update its Wi-Fi chip.");
        return true;
    }
    if (!lx_c6_check_image(C6_FILE, ver, sizeof(ver), why, sizeof(why))) {
        snprintf(text, sizeof(text), "%s is not usable:\n%s", C6_FILE, why);
        upd_message(LV_SYMBOL_WARNING "  Wi-Fi chip update", text);
        return true;
    }
    const char *cur = lx_c6_version();
    if (strcmp(cur, ver) == 0) return false;   /* already on it: carry on with the launcher */
    /* the stock build of the chip's own version (an old card image, before 0.39.3 kept after its install):
     * installing it would only take ESP-NOW away */
    size_t vl = strlen(ver);
    if (strncmp(cur, ver, vl) == 0 && strncmp(cur + vl, "-lx", 3) == 0) return false;
    c6_ask(ver, on_c6_install);
    return true;
}

/* The release's C6 firmware, when it is another version than the chip runs and fits this launcher */
static bool c6_online_wanted(void)
{
    const char *v = lx_update_online_c6_version(), *host = lx_c6_fw_version();
    int a, b, c, d;
    return v[0] && lx_c6_update_supported() && strcmp(v, lx_c6_version()) != 0 &&
           sscanf(v, "%d.%d", &a, &b) == 2 && sscanf(host, "%d.%d", &c, &d) == 2 && a == c && b == d;
}

static void on_c6_download(lv_event_t *ev)
{
    upd_close();
    upd_box("Downloading the Wi-Fi chip firmware...", false);
    s_upd_online = true;
    lx_update_online_download_c6();
}

/* A launcher update waiting online: a red dot on the Settings gear and on its
 * Update button. Checked quietly once Wi-Fi is up (after the Store's catalogue
 * fetch), then every 12 hours; never while an app runs. */
static bool s_bg_check;         /* the online check running is the quiet one */

static void upd_dot_set(bool on)
{
    lv_obj_t *d[2] = { s_gear_dot, s_upd_dot };
    for (int i = 0; i < 2; i++) {
        if (!d[i]) continue;
        if (on) lv_obj_remove_flag(d[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(d[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void upd_bg_tick(void)
{
    static int64_t up_since, next;
    if (s_bg_check) {
        lx_online_state_t st = lx_update_online_state();
        if (st == LX_ONLINE_BUSY) return;
        s_bg_check = false;
        if (st == LX_ONLINE_AVAILABLE) upd_dot_set(true);
        else if (st == LX_ONLINE_LATEST) upd_dot_set(false);
        if (st == LX_ONLINE_FAILED) ESP_LOGW(TAG, "update check: %s", lx_update_online_error());
        else ESP_LOGI(TAG, "update check: %s", st == LX_ONLINE_AVAILABLE ? lx_update_online_version() : "latest");
        lx_update_online_reset();
        return;
    }
    int64_t now = esp_timer_get_time();
    if (lx_net_state() != LX_NET_CONNECTED) {
        up_since = 0;
        return;
    }
    if (!up_since) up_since = now;
    if (now - up_since < 5000000 || now < next || s_upd_online || s_upd_box || s_c6_updating || setup_active() ||
        lx_update_online_state() != LX_ONLINE_IDLE || lx_appstore_state() != LX_APPSTORE_IDLE) return;
    next = now + 12LL * 3600 * 1000000;
    s_bg_check = true;
    lx_update_online_check();
}

static void on_upd_check(lv_event_t *ev)
{
    if (c6_offer()) return;
    if (lx_net_state() != LX_NET_CONNECTED) {
        char t[48];
        snprintf(t, sizeof(t), "%s.", net_first());
        upd_message("Launcher update", t);
        return;
    }
    s_upd_online = true;
    upd_box("Checking for updates...", false);
    if (s_bg_check) s_bg_check = false;     /* the quiet check is running: follow it instead */
    else lx_update_online_check();
}

static void upd_online_tick(void)
{
    char buf[96];
    switch (lx_update_online_state()) {
    case LX_ONLINE_BUSY:
        if (lx_update_online_percent() > 0 && s_upd_text) {
            snprintf(buf, sizeof(buf), "Downloading... %d%%", lx_update_online_percent());
            lv_label_set_text(s_upd_text, buf);
        }
        break;
    case LX_ONLINE_AVAILABLE:
        upd_dot_set(true);
        upd_close();
        snprintf(buf, sizeof(buf), "Install launcher %s?\nThis version: %s",
                 lx_update_online_version(), LX_LAUNCHER_VERSION);
        upd_box(buf, true);
        lx_update_online_reset();
        break;
    case LX_ONLINE_LATEST:
        upd_dot_set(false);
        s_upd_online = false;
        upd_close();
        lx_update_online_reset();
        if (c6_online_wanted()) c6_ask(lx_update_online_c6_version(), on_c6_download);
        else upd_message("Launcher update", "This is the latest version.");
        break;
    case LX_ONLINE_C6_READY:
        s_upd_online = false;
        lx_update_online_reset();
        on_c6_install(NULL);            /* checked by its SHA-256; lx_c6 checks the image again */
        break;
    case LX_ONLINE_FAILED:
        s_upd_online = false;
        upd_close();
        snprintf(buf, sizeof(buf), "%s", lx_update_online_error());
        lx_update_online_reset();
        upd_message("Launcher update", buf);
        break;
    case LX_ONLINE_READY:
        s_upd_online = false;
        lx_update_online_reset();
        s_upd_go = true;
        break;
    default: break;
    }
}

static void upd_offer(bool boot)
{
    char ver[32], text[128];
    if (boot && lx_update_rolled_back()) {
        upd_message(LV_SYMBOL_WARNING "  Update failed",
                    "The new launcher did not start, so the previous version was restored.");
        return;
    }
    if (!lx_update_available(ver, sizeof(ver))) return;
    snprintf(text, sizeof(text), "Install launcher %s from the %s?\nThis version: %s",
             ver, lx_update_source(), LX_LAUNCHER_VERSION);
    s_upd_box = lv_msgbox_create(NULL);
    lv_msgbox_add_title(s_upd_box, LV_SYMBOL_DOWNLOAD "  Launcher update");
    s_upd_text = lv_msgbox_add_text(s_upd_box, text);
    lv_obj_t *yes = lv_msgbox_add_footer_button(s_upd_box, "Install");
    lv_obj_t *no = lv_msgbox_add_footer_button(s_upd_box, "Later");
    lv_obj_add_event_cb(yes, on_upd_install, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(no, on_upd_later, LV_EVENT_CLICKED, NULL);
    lv_obj_set_width(s_upd_box, 520);
    focus_clear_list();
    focus_add(yes);
    focus_add(no);
    focus_set(yes);
}

static void upd_install(void)
{
    s_upd_go = false;
    esp_err_t err = lx_update_install(upd_progress);
    if (err == ESP_OK) {
        lv_label_set_text(s_upd_text, "Done. Restarting...");
        lv_refr_now(s_disp);
        vTaskDelay(pdMS_TO_TICKS(800));
        esp_restart();
    }
    char buf[80];
    snprintf(buf, sizeof(buf), "Install failed: %s", esp_err_to_name(err));
    lv_label_set_text(s_upd_text, buf);
}

/* ── For the other launcher screens (home_ui.h) ──────────────────────── */

int ui_dx(void)                 { return s_dx; }
int ui_dy(void)                 { return s_dy; }
void ui_focus_clear(void)       { focus_clear_list(); }
void ui_focus_add(lv_obj_t *o)  { focus_add(o); }
void ui_focus_set(lv_obj_t *o)  { focus_set(o); }
lv_obj_t *ui_focus_get(void)    { return s_focused; }
void ui_focus_style(lv_obj_t *o, int radius)                    { focus_style(o, radius); }
void ui_message(const char *title, const char *text)            { upd_message(title, text); }
bool home_show_dev(void)        { return s_show_dev; }
int home_app_count(void)        { return s_ninstalled; }

void ui_ask_text(const char *title, bool password, int max, void (*done)(const char *text))
{
    s_pw_mode = PW_CB;
    s_pw_cb = done;
    lv_label_set_text(s_pw_title, title);
    lv_textarea_set_password_mode(s_pw_text, password);
    lv_textarea_set_max_length(s_pw_text, max > 63 ? 63 : max);
    lv_textarea_set_text(s_pw_text, "");
    ui_focus_drop();
    lv_screen_load(s_pw_scr);
    focus_clear_list();
}

bool ui_clock_open(void (*closed)(bool saved))
{
    if (!s_clk_scr) return false;
    on_clk_open(NULL);
    s_clk_cb = closed;
    return true;
}

void home_update_online(void)
{
    s_upd_online = true;
    upd_box("Downloading...", false);
    lx_update_online_download();
}

bool home_after_error(void)
{
    esp_reset_reason_t why = esp_reset_reason();
    return s_crash_box || why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT ||
           why == ESP_RST_WDT;
}

void ui_focus_drop(void)
{
    if (s_focused) lv_obj_remove_state(s_focused, LV_STATE_FOCUSED);
    s_focused = NULL;
}

lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *text)
{
    return label(parent, font, color, text);
}

lv_obj_t *ui_panel(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    return panel(parent, x, y, w, h, radius);
}

lv_obj_t *ui_button(lv_obj_t *parent, int x, int y, int w, const char *text, lv_event_cb_t cb)
{
    return wifi_button(parent, x, y, w, text, cb);
}

lv_obj_t *ui_icon(lv_obj_t *parent, const char *src, const char *key, const char *name, int size)
{
    return icon_box(parent, src, key, name, false, size);
}

lv_obj_t *ui_screen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(scr, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(scr, LV_GRAD_DIR_VER, 0);
    return scr;
}

void home_launch(const char *path)
{
    if (s_launch_image) heap_caps_free(s_launch_image);
    s_launch_image = NULL;
    s_launch_image_len = 0;
    snprintf(s_launch, sizeof(s_launch), "%s", path);
}

void home_launch_memory(const char *path, void *image, size_t image_len)
{
    if (s_launch_image) heap_caps_free(s_launch_image);
    s_launch_image = image;
    s_launch_image_len = image_len;
    snprintf(s_launch, sizeof(s_launch), "%s", path);
}

/* ── LVGL glue ─────────────────────────────────────────────────────────── */

static uint32_t tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void flush_cb(lv_display_t *d, const lv_area_t *area, uint8_t *px)
{
    if (lv_display_flush_is_last(d) && lx_app_state() == LX_APP_IDLE)
        lx_comp_launcher_present(s_frame);
    lv_display_flush_ready(d);
}

#define DIM_AFTER_US   180000000LL      /* home screen left alone: dim */
#define DIM_PERCENT    15
static int64_t s_last_input;
static bool s_dimmed;

static void dim_tick(void)
{
    bool idle = esp_timer_get_time() - s_last_input > DIM_AFTER_US;
    if (idle == s_dimmed) return;
    s_dimmed = idle;
    bsp_display_backlight(idle && s_brightness > DIM_PERCENT ? DIM_PERCENT : s_brightness);
}

/* Back from an app, the home screen takes about a second to list the card and draw its tiles again, with the
 * app's last picture (often its menu, "Exit" lit) still on the glass. A second tap or press made then, or a finger
 * not yet lifted, must not start the tile that turns up under it: nothing counts until the grid has been drawn
 * and a third of a second more, nor a touch that is already down then, until it lifts. */
#define BACK_QUIET_US 300000
static int64_t s_touch_quiet_until;
static bool s_touch_wait_lift;
static int s_back_draws;            /* lv_timer_handler calls still to go before the grid counts as drawn */

/* A USB mouse is also an LVGL pointer in the launcher. Keep its cursor out of the way while idle. */
#define MOUSE_CURSOR_HIDE_US (1800LL * 1000)
static lv_indev_t *s_mouse_indev;
static lv_obj_t *s_mouse_cursor;
static int32_t s_mouse_x, s_mouse_y;
static int64_t s_mouse_last_activity;
static bool s_mouse_positioned;

static void mouse_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    papp_mouse_t mouse;
    lx_input_mouse(&mouse);

    int w, h;
    lx_comp_display_size(&w, &h);
    if (!s_mouse_positioned) {
        s_mouse_x = w / 2;
        s_mouse_y = h / 2;
        s_mouse_positioned = true;
    }

    int64_t now = esp_timer_get_time();
    bool moved = mouse.dx || mouse.dy;
    bool pressed = (mouse.buttons | mouse.clicks) & PAPP_MOUSE_LEFT;
    if (mouse.connected && (moved || mouse.buttons || mouse.clicks || mouse.wheel || mouse.hwheel)) {
        /* Touchpad counts are small; a modest gain makes the full 1024x600 panel reachable. */
        s_mouse_x = LV_CLAMP(0, s_mouse_x + (int64_t)mouse.dx * 2, w - 1);
        s_mouse_y = LV_CLAMP(0, s_mouse_y + (int64_t)mouse.dy * 2, h - 1);
        s_mouse_last_activity = now;
        s_last_input = now;
        if (s_mouse_cursor) lv_obj_remove_flag(s_mouse_cursor, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_mouse_cursor && now - s_mouse_last_activity >= MOUSE_CURSOR_HIDE_US)
        lv_obj_add_flag(s_mouse_cursor, LV_OBJ_FLAG_HIDDEN);

    data->point.x = s_mouse_x;
    data->point.y = s_mouse_y;
    data->state = mouse.connected && pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void mouse_cursor_create(void)
{
    static const lv_point_precise_t cursor_points[] = {
        { 0, 0 }, { 0, 22 }, { 6, 16 }, { 10, 24 }, { 13, 22 }, { 9, 14 }, { 17, 14 }, { 0, 0 }
    };

    s_mouse_cursor = lv_obj_create(lv_layer_sys());
    lv_obj_remove_style_all(s_mouse_cursor);
    lv_obj_set_size(s_mouse_cursor, 20, 26);
    lv_obj_remove_flag(s_mouse_cursor, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_mouse_cursor, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *outline = lv_line_create(s_mouse_cursor);
    lv_line_set_points(outline, cursor_points, sizeof(cursor_points) / sizeof(cursor_points[0]));
    lv_obj_set_style_line_color(outline, lv_color_hex(0x07111F), 0);
    lv_obj_set_style_line_width(outline, 4, 0);
    lv_obj_set_style_line_rounded(outline, true, 0);
    lv_obj_remove_flag(outline, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *face = lv_line_create(s_mouse_cursor);
    lv_line_set_points(face, cursor_points, sizeof(cursor_points) / sizeof(cursor_points[0]));
    lv_obj_set_style_line_color(face, lv_color_white(), 0);
    lv_obj_set_style_line_width(face, 1, 0);
    lv_obj_set_style_line_rounded(face, true, 0);
    lv_obj_remove_flag(face, LV_OBJ_FLAG_CLICKABLE);

    s_mouse_indev = lv_indev_create();
    lv_indev_set_type(s_mouse_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_mouse_indev, mouse_read);
    lv_indev_set_cursor(s_mouse_indev, s_mouse_cursor);
}

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    bsp_touch_point_t p[1];
    if (s_touch_wait_lift) {
        bool down = (bsp_info()->caps & BSP_CAP_TOUCH) && bsp_touch_read(p, 1) > 0;
        if (!down && esp_timer_get_time() >= s_touch_quiet_until) s_touch_wait_lift = false;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if ((bsp_info()->caps & BSP_CAP_TOUCH) && bsp_touch_read(p, 1) > 0) {
        data->point.x = p[0].x;
        data->point.y = p[0].y;
        data->state = LV_INDEV_STATE_PRESSED;
        s_last_input = esp_timer_get_time();
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

/* The on-screen keyboards of the password and search screens: hidden while a real keyboard is attached
 * (a USB one, or the board's own), which types into those screens itself (poll_keys). */
/* The on-screen keyboard is an lv_keyboard, i.e. a button matrix whose keys are not in s_focusable[],
 * so the launcher's spatial focus had nothing to land on and the pad could not type a password. Drive
 * the matrix instead: directions move its own selection, A replays the value-changed event LVGL sends
 * when a key is touched, and the keyboard's own handler does the rest (char, backspace, ready, cancel). */
static void kb_shape(lv_obj_t *kb)
{
    lv_obj_set_style_bg_color(kb, C_ACCENT, LV_PART_ITEMS | LV_STATE_FOCUSED);
    lv_obj_set_style_text_color(kb, C_BG_TOP, LV_PART_ITEMS | LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(kb, 2, LV_PART_ITEMS | LV_STATE_FOCUSED);
    lv_obj_set_style_border_color(kb, C_TEXT, LV_PART_ITEMS | LV_STATE_FOCUSED);
}

static lv_obj_t *screen_keyboard(void)
{
    lv_obj_t *kb = NULL;
    if (lv_screen_active() == s_pw_scr) kb = s_pw_kb;
    else if (s_find_scr && lv_screen_active() == s_find_scr) kb = s_find_kb;
    else if ((kb = store_keyboard())) return kb;
    if (!kb || lv_obj_has_flag(kb, LV_OBJ_FLAG_HIDDEN)) return NULL;   /* a real keyboard types instead */
    return kb;
}

static void kb_move(lv_obj_t *kb, uint32_t key)
{
    lv_obj_add_state(kb, LV_STATE_FOCUSED);          /* the selected key inherits the matrix's state */
    lv_obj_send_event(kb, LV_EVENT_KEY, &key);
}

static void kb_enter(lv_obj_t *kb)
{
    lv_obj_add_state(kb, LV_STATE_FOCUSED);
    if (lv_buttonmatrix_get_selected_button(kb) == LV_BUTTONMATRIX_BUTTON_NONE) {
        uint32_t right = LV_KEY_RIGHT;               /* first press lands on the first key, not nowhere */
        lv_obj_send_event(kb, LV_EVENT_KEY, &right);
    }
    lv_obj_send_event(kb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void onscreen_keyboards(void)
{
    const bool real = lx_input_keyboard_attached();
    lv_obj_t *kbs[2] = { s_pw_kb, s_find_kb };
    for (int i = 0; i < 2; i++) {
        if (!kbs[i] || lv_obj_has_flag(kbs[i], LV_OBJ_FLAG_HIDDEN) == real) continue;
        if (real) lv_obj_add_flag(kbs[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(kbs[i], LV_OBJ_FLAG_HIDDEN);
    }
}

/* Gamepad and keyboard: directions move the focus; on a slider left/right
 * change its value; A / Start / Enter click; B / Esc go back. */
static void poll_keys(void)
{
    onscreen_keyboards();
    papp_input_event_t ev;
    while (lx_input_poll_event(&ev)) {
        s_last_input = esp_timer_get_time();
        int dx = 0, dy = 0, ok = 0, back = 0, menu = 0;
        if (ev.type == PAPP_EV_BUTTON_DOWN) {
            lv_obj_t *kb = screen_keyboard();
            if (kb) {
                switch (ev.code) {
                case 16: kb_move(kb, LV_KEY_UP);    continue;
                case 17: kb_move(kb, LV_KEY_DOWN);  continue;
                case 18: kb_move(kb, LV_KEY_LEFT);  continue;
                case 19: kb_move(kb, LV_KEY_RIGHT); continue;
                case 0:  kb_enter(kb);              continue;   /* A types the selected key */
                case 9:  kb_enter(kb);              continue;   /* START does the same */
                default: break;                                 /* B still closes the screen */
                }
            }
            switch (ev.code) {
            case 16: dy = -1; break;
            case 17: dy = 1; break;
            case 18: dx = -1; break;
            case 19: dx = 1; break;
            case 0: case 9: ok = 1; break;          /* A, START */
            case 1: back = 1; break;                /* B */
            case 2: case 3: menu = 1; break;        /* X, Y */
            default: break;
            }
        } else if (ev.type == PAPP_EV_KEY_DOWN) {
            if (lv_screen_active() == s_pw_scr) {   /* a USB keyboard types the password */
                if (ev.code == 0x28 || ev.code == 0x58) {
                    pw_accept();
                } else if (ev.code == 0x2A) {
                    lv_textarea_delete_char(s_pw_text);
                } else if (ev.code == 0x29) {
                    pw_close();
                } else if (ev.text >= 32 && ev.text < 127) {
                    lv_textarea_add_char(s_pw_text, ev.text);
                }
                continue;
            }
            bool arrow = ev.code >= 0x4F && ev.code <= 0x52;
            if (s_find_scr && lv_screen_active() == s_find_scr &&
                (ev.code == 0x4F || ev.code == 0x50)) { /* Left / Right move the query caret */
                if (ev.code == 0x4F) lv_textarea_cursor_right(s_find_text);
                else lv_textarea_cursor_left(s_find_text);
                continue;
            }
            if (s_find_scr && lv_screen_active() == s_find_scr && !arrow) {   /* typing the search */
                if (ev.code == 0x28 || ev.code == 0x58) find_go();
                else if (ev.code == 0x2A) lv_textarea_delete_char(s_find_text);
                else if (ev.code == 0x4C) lv_textarea_delete_char_forward(s_find_text);
                else if (ev.code == 0x4A) lv_textarea_set_cursor_pos(s_find_text, 0);
                else if (ev.code == 0x4D) lv_textarea_set_cursor_pos(s_find_text, LV_TEXTAREA_CURSOR_LAST);
                else if (ev.code == 0x29) find_close();
                else if (ev.text >= 32 && ev.text < 127) lv_textarea_add_char(s_find_text, ev.text);   /* at the caret */
                continue;
            }
            if (store_key(ev.code, ev.text)) continue;     /* the Store's search */
            if (lv_screen_active() == s_home && !s_menu && !s_crash_box && isalnum(ev.text) &&
                lv_obj_get_child_count(lv_layer_top()) == 0) {
                char first[2] = { (char)ev.text, 0 };      /* a letter on the home screen starts a search */
                find_open(first);
                continue;
            }
            switch (ev.code) {
            case 0x52: dy = -1; break;
            case 0x51: dy = 1; break;
            case 0x50: dx = -1; break;
            case 0x4F: dx = 1; break;
            case 0x28: case 0x58: case 0x2C: ok = 1; break;   /* Enter, keypad Enter, Space */
            case 0x29: case 0x2A: back = 1; break;            /* Esc, Backspace */
            case 0x2B: case 0x65: menu = 1; break;            /* Tab, Menu */
            default: break;
            }
        } else {
            continue;
        }
        if (s_crash_box) {
            if (ok || back) lv_obj_send_event(s_crash_ok, LV_EVENT_CLICKED, NULL);
            continue;
        }
        if (setup_key(dx, dy, ok, back)) {
            /* a setup screen took it */
        } else if (dx < 0 && s_clk_scr && s_focused == s_clk_box[CF_DAY]) {
            focus_set(s_clk_tz);                    /* up / down belong to the field: left of Day = zone */
        } else if (dy && s_clk_scr && clk_field_of(s_focused) >= 0) {
            clk_step(clk_field_of(s_focused), -dy);
        } else if (ok && s_clk_scr && clk_field_of(s_focused) >= 0) {
            focus_set(s_clk_save);                  /* up / down change the field: A goes on to Save */
        } else if (dx && s_clk_tz && s_focused == s_clk_tz) {
            int n = lv_dropdown_get_option_count(s_clk_tz);
            lv_dropdown_set_selected(s_clk_tz, (lv_dropdown_get_selected(s_clk_tz) + n + dx) % n);
            on_clk_tz(NULL);
        } else if (dx && s_focused == s_wifi_tz) {
            int n = lv_dropdown_get_option_count(s_wifi_tz);
            lv_dropdown_set_selected(s_wifi_tz, (lv_dropdown_get_selected(s_wifi_tz) + n + dx) % n);
            on_wifi_tz(NULL);
        } else if (dx && s_focused && lv_obj_check_type(s_focused, &lv_slider_class)) {
            lv_slider_set_value(s_focused, lv_slider_get_value(s_focused) + dx * 5, LV_ANIM_OFF);
            lv_obj_send_event(s_focused, LV_EVENT_VALUE_CHANGED, NULL);
            save_settings();
        } else if (dx || dy) {
            focus_move(dx, dy);
        } else if (ok && lv_screen_active() == s_pw_scr && s_pw_mode != PW_WIFI && s_pw_mode != PW_CB) {
            pw_accept();
        } else if (ok && s_focused && lv_obj_check_type(s_focused, &lv_switch_class)) {
            /* a sent CLICKED doesn't toggle an LVGL switch (only a real press does) */
            if (lv_obj_has_state(s_focused, LV_STATE_CHECKED)) lv_obj_remove_state(s_focused, LV_STATE_CHECKED);
            else lv_obj_add_state(s_focused, LV_STATE_CHECKED);
            lv_obj_send_event(s_focused, LV_EVENT_VALUE_CHANGED, NULL);
        } else if (ok && s_focused) {
            lv_obj_send_event(s_focused, LV_EVENT_CLICKED, NULL);
        } else if (menu && s_focused && !s_menu && lv_obj_get_parent(s_focused) == s_grid) {
            tile_menu(lv_obj_get_user_data(s_focused));
        } else if (back && s_menu) {
            menu_close();
        } else if (back && lv_screen_active() == s_home && s_folder[0]) {
            folder_leave();
        } else if (back && s_find_scr && lv_screen_active() == s_find_scr) {
            find_close();
        } else if (back && lv_screen_active() == s_settings) {
            show_home();
        } else if (back && s_clk_scr && lv_screen_active() == s_clk_scr) {
            clk_leave(false);
        } else if (back && lv_screen_active() == s_wifi_scr) {
            show_settings();
        } else if (back && store_back()) {
            /* a Store screen took it */
        } else if (back && lv_screen_active() == s_pw_scr) {
            pw_close();
        }
    }
}

/* The left stick moves the focus like the D-pad, on every connected pad. A pad without a hat already
 * gets its stick as D-pad buttons from lx_input (past 16000), which poll_keys handles: the same
 * threshold here, and a pad whose D-pad bits are set is left to poll_keys, so a push moves once. */
static void poll_stick_navigation(void)
{
    enum { DEADZONE = 16000 };
    const uint32_t DPAD = PAPP_BTN_UP | PAPP_BTN_DOWN | PAPP_BTN_LEFT | PAPP_BTN_RIGHT;
    static int last_dir;
    static int64_t repeat_at;
    int dir = 0;
    for (int i = 0; i < PAPP_MAX_PLAYERS && !dir; i++) {
        papp_gamepad_t g = { 0 };
        if (!lx_input_gamepad(i, &g) || (g.buttons & DPAD)) continue;
        int ax = abs((int)g.lx), ay = abs((int)g.ly);
        if (ax < DEADZONE && ay < DEADZONE) continue;
        if (ax > ay) dir = g.lx < 0 ? 1 : 2;    /* left, right */
        else         dir = g.ly < 0 ? 3 : 4;    /* up, down */
    }
    int64_t now = esp_timer_get_time();
    if (!dir) {
        last_dir = 0;
        return;
    }
    if (dir != last_dir) {
        last_dir = dir;
        repeat_at = now + 350000;
    } else if (now < repeat_at) {
        return;
    } else {
        repeat_at = now + 150000;
    }
    s_last_input = now;
    switch (dir) {
    case 1: focus_move(-1, 0); break;
    case 2: focus_move(1, 0); break;
    case 3: focus_move(0, -1); break;
    case 4: focus_move(0, 1); break;
    }
}

/* Select + Y anywhere: the visible picture, landscape, as a BMP on the card */
static void screenshot(void)
{
    lx_comp_screenshot(NULL, 0);
}

static void screenshot_tick(void)
{
    static bool held;
    papp_gamepad_t g = { 0 };
    lx_input_gamepad(0, &g);
    bool now = (g.buttons & (PAPP_BTN_SELECT | PAPP_BTN_Y)) == (PAPP_BTN_SELECT | PAPP_BTN_Y);
    if (now && !held) screenshot();
    held = now;
}

static void launch(const char *path)
{
    char err[160];
    if (store_installing()) {           /* the download writes to the card */
        upd_message("Please wait", "An app is being downloaded. Start it again when it is done.");
        return;
    }
    remember_last(path);
    ESP_LOGI(TAG, "starting %s", path);
    if (lx_app_launch(path, 0, NULL, err, sizeof(err)) != ESP_OK) {
        lv_obj_t *mb = lv_msgbox_create(NULL);
        lv_msgbox_add_title(mb, "Cannot start the app");
        lv_msgbox_add_text(mb, err);
        lv_msgbox_add_close_button(mb);
    }
}

/* ── Start at boot ──────────────────────────────────────────────────────
 * Settings → At boot names an app (chosen in the search screen) that starts by itself after the
 * launcher boots. For AUTOSTART_WAIT_US first a screen says so; a touch held on it (also one already
 * down when it comes up, so the screen can be held from power-on) or any button or key opens a menu:
 * back to the launcher, or start the app now. The app is not started after a crash (an app's crash
 * record, or the launcher's own panic or watchdog), so a bad app can't keep the board restarting. */

#define AUTOSTART_FILE    "/sd/config/autostart.txt"
#define AUTOSTART_WAIT_US 2500000
#define AUTOSTART_HOLD_US 300000

static char s_auto[160];            /* the .papp, "" = none */
static int s_auto_state;            /* 0 nothing, 1 the starting screen, 2 the menu */
static int64_t s_auto_end, s_auto_down_since;
static lv_obj_t *s_auto_scr, *s_auto_bar, *s_auto_box;

static void autostart_name(const char *path, char *out, size_t len)
{
    papp_manifest_t m;
    if (lx_app_read_manifest(path, &m) == ESP_OK && m.name[0]) {
        snprintf(out, len, "%s", m.name);
        return;
    }
    const char *b = strrchr(path, '/');
    snprintf(out, len, "%s", b ? b + 1 : path);
    char *dot = strrchr(out, '.');
    if (dot) *dot = 0;
}

static void autostart_load(void)
{
    s_auto[0] = 0;
    FILE *f = fopen(AUTOSTART_FILE, "r");
    if (!f) return;
    if (fgets(s_auto, sizeof(s_auto), f)) s_auto[strcspn(s_auto, "\r\n")] = 0;
    fclose(f);
}

static void autostart_show(void)
{
    if (!s_auto_val) return;
    char name[48];
    if (s_auto[0]) autostart_name(s_auto, name, sizeof(name));
    lv_label_set_text(s_auto_val, s_auto[0] ? name : "None");
}

/* The search screen's choice ("" = None): saved, and back to Settings */
static void autostart_pick(const char *path)
{
    snprintf(s_auto, sizeof(s_auto), "%s", path);
    mkdir("/sd/config", 0775);
    if (!s_auto[0]) {
        unlink(AUTOSTART_FILE);
    } else {
        FILE *f = fopen(AUTOSTART_FILE, "w");
        if (f) { fprintf(f, "%s\n", s_auto); fclose(f); }
    }
    ESP_LOGI(TAG, "at boot: %s", s_auto[0] ? s_auto : "nothing");
    autostart_show();
    find_close();                       /* pick mode: back to Settings */
}

static void on_auto_click(lv_event_t *ev)
{
    s_find_pick = true;
    find_open("");
}

/* An app moved to another folder (move_app): the setting follows it */
static void autostart_moved(const char *from_dir, const char *to_dir)
{
    size_t n = strlen(from_dir);
    if (!s_auto[0] || strncmp(s_auto, from_dir, n) || s_auto[n] != '/') return;
    char p[160];
    snprintf(p, sizeof(p), "%s%s", to_dir, s_auto + n);
    snprintf(s_auto, sizeof(s_auto), "%s", p);
    FILE *f = fopen(AUTOSTART_FILE, "w");
    if (f) { fprintf(f, "%s\n", s_auto); fclose(f); }
    autostart_show();
}

static void autostart_close_menu(void)
{
    if (s_auto_box) lv_msgbox_close(s_auto_box);
    s_auto_box = NULL;
    s_auto_state = 0;
    s_focused = NULL;
    home_focus_list();
}

static void on_auto_quit(lv_event_t *ev)  { autostart_close_menu(); }
static void on_auto_start(lv_event_t *ev)
{
    autostart_close_menu();
    snprintf(s_launch, sizeof(s_launch), "%s", s_auto);
}

static void autostart_menu(void)
{
    if (s_auto_scr) { lv_obj_delete(s_auto_scr); s_auto_scr = NULL; }
    char name[48], text[96], start[64];
    autostart_name(s_auto, name, sizeof(name));
    snprintf(text, sizeof(text), "%s is set to start at boot.", name);
    snprintf(start, sizeof(start), LV_SYMBOL_PLAY " Start %s", name);
    lv_obj_t *mb = s_auto_box = lv_msgbox_create(NULL);
    lv_msgbox_add_title(mb, LV_SYMBOL_HOME "  Start at boot");
    lv_msgbox_add_text(mb, text);
    lv_obj_t *quit = lv_msgbox_add_footer_button(mb, "Quit to launcher");
    lv_obj_t *go = lv_msgbox_add_footer_button(mb, start);
    lv_obj_add_event_cb(quit, on_auto_quit, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(go, on_auto_start, LV_EVENT_CLICKED, NULL);
    lv_obj_set_width(mb, 560);
    focus_clear_list();
    focus_add(quit);
    focus_add(go);
    focus_set(quit);
    /* the touch that is still down is the one that asked: it may not press a button as it lifts */
    s_touch_wait_lift = true;
    s_touch_quiet_until = esp_timer_get_time() + BACK_QUIET_US;
    lx_input_flush();
    s_auto_state = 2;
    ESP_LOGI(TAG, "at boot: held, asking");
}

/* home_start: the starting screen, if an app is set and may start */
static void autostart_begin(void)
{
    autostart_load();
    if (!s_auto[0]) return;
    struct stat st;
    esp_reset_reason_t why = esp_reset_reason();
    const char *skip = stat(s_auto, &st) != 0 ? "the app is not on the card"
                     : s_crash_box ? "the app crashed last time"
                     : why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT ||
                       why == ESP_RST_WDT ? "the launcher restarted after an error" : NULL;
    if (skip) {
        ESP_LOGW(TAG, "at boot: not starting %s: %s", s_auto, skip);
        return;
    }
    char name[48], text[80];
    autostart_name(s_auto, name, sizeof(name));
    snprintf(text, sizeof(text), "Starting %s", name);
    lv_obj_t *s = s_auto_scr = lv_obj_create(lv_layer_top());     /* over the home screen, takes the touches */
    lv_obj_remove_style_all(s);
    lv_obj_set_size(s, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s, C_BG_TOP, 0);
    lv_obj_set_style_bg_grad_color(s, C_BG_BOTTOM, 0);
    lv_obj_set_style_bg_grad_dir(s, LV_GRAD_DIR_VER, 0);
    lv_obj_add_flag(s, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *t = label(s, &lv_font_montserrat_28, C_TEXT, text);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -50);
    lv_obj_t *h = label(s, &lv_font_montserrat_20, C_DIM, "Touch and hold the screen to stay in the launcher");
    lv_obj_align(h, LV_ALIGN_CENTER, 0, 0);
    s_auto_bar = lv_bar_create(s);
    lv_obj_set_size(s_auto_bar, 360, 10);
    lv_obj_align(s_auto_bar, LV_ALIGN_CENTER, 0, 50);
    lv_bar_set_range(s_auto_bar, 0, 100);
    lv_obj_set_style_bg_color(s_auto_bar, C_BLUE, LV_PART_INDICATOR);
    s_auto_end = esp_timer_get_time() + AUTOSTART_WAIT_US;
    s_auto_down_since = 0;
    s_auto_state = 1;
    ESP_LOGI(TAG, "at boot: %s in %d s unless held", s_auto, AUTOSTART_WAIT_US / 1000000);
}

/* home_task, while the starting screen is up */
static void autostart_tick(void)
{
    int64_t now = esp_timer_get_time();
    bsp_touch_point_t p[1];
    bool down = (bsp_info()->caps & BSP_CAP_TOUCH) && bsp_touch_read(p, 1) > 0;
    if (!down) s_auto_down_since = 0;
    else if (!s_auto_down_since) s_auto_down_since = now;
    bool asked = down && now - s_auto_down_since >= AUTOSTART_HOLD_US;
    papp_input_event_t ev;
    while (lx_input_poll_event(&ev))
        if (ev.type == PAPP_EV_BUTTON_DOWN || ev.type == PAPP_EV_KEY_DOWN) asked = true;
    if (asked) {
        autostart_menu();
        return;
    }
    if (lx_app_state() != LX_APP_IDLE) {           /* something else started one (DevLink) */
        ESP_LOGI(TAG, "at boot: an app is already running");
        lv_obj_delete(s_auto_scr);
        s_auto_scr = NULL;
        s_auto_state = 0;
        return;
    }
    if (now < s_auto_end) {
        lv_bar_set_value(s_auto_bar, (int)(100 - (s_auto_end - now) * 100 / AUTOSTART_WAIT_US), LV_ANIM_OFF);
        return;
    }
    lv_obj_delete(s_auto_scr);
    s_auto_scr = NULL;
    s_auto_state = 0;
    snprintf(s_launch, sizeof(s_launch), "%s", s_auto);
}

/* Once, on a launcher that still has the old partition table (lx_layout.c): two 6.5 MB slots */
static void layout_progress(int percent)
{
    char buf[160];
    snprintf(buf, sizeof(buf), "Moving the launcher to the bigger flash layout.\n"
             "Don't turn the board off (about 30 s).\n\n%d%%", percent);
    lv_label_set_text(s_upd_text, buf);
    lv_refr_now(s_disp);
}

static void layout_move(void)
{
    if (!lx_update_layout_old()) return;
    upd_box("", false);
    layout_progress(0);
    esp_err_t err = lx_update_layout_migrate(layout_progress);
    if (err == ESP_OK) {
        lv_label_set_text(s_upd_text, "Done. Restarting...");
        lv_refr_now(s_disp);
        vTaskDelay(pdMS_TO_TICKS(800));
        esp_restart();
    }
    lv_msgbox_close(s_upd_box);
    s_upd_box = s_upd_text = NULL;
    char buf[200];
    snprintf(buf, sizeof(buf), "The flash layout was not changed (%s). If the board doesn't start after the next "
             "restart, flash the full image over USB.", esp_err_to_name(err));
    upd_message(LV_SYMBOL_WARNING "  Flash layout", buf);
}

static void home_task(void *arg)
{
    bool was_running = false, confirmed = false, offered = false, layout = false;
    for (;;) {
        if (!confirmed && esp_timer_get_time() > CONFIRM_AFTER_US) {
            lx_update_confirm();
            confirmed = true;
        }
        if (confirmed && !layout && lx_app_state() == LX_APP_IDLE && !s_upd_box) {
            layout = true;
            layout_move();
        }
        if (lx_app_state() != LX_APP_IDLE) {
            s_last_input = esp_timer_get_time();
            if (s_dimmed) dim_tick();
            screenshot_tick();
            if (!was_running) {
                if (!lx_devlink_network_enabled()) lx_net_pause(true);
                char p[128];                              /* also apps started over DevLink */
                snprintf(p, sizeof(p), "%s", lx_app_path());
                if (p[0] && strcmp(p, s_last) != 0) remember_last(p);
            }
            was_running = true;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (was_running) {                      /* back from an app: redraw everything */
            was_running = false;
            lx_net_pause(false);
            lx_input_flush();
            s_volume = lx_audio_master_volume_get();
            lv_slider_set_value(s_vol_slider, s_volume, LV_ANIM_OFF);
            apply_settings();
            if (lv_screen_active() != s_home) lv_screen_load(s_home);
            /* The home screen as it was, at once: listing the card again takes most of a second, and until
             * something is drawn the app's last picture stays up, looking as if leaving it had not worked. */
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(NULL);
            s_focused = NULL;
            refresh_home();
            lv_obj_invalidate(lv_screen_active());
            s_touch_quiet_until = INT64_MAX;    /* set once the grid is drawn, below */
            s_touch_wait_lift = true;
            s_back_draws = 3;
        }
        if (confirmed && !offered && !s_crash_box) {
            offered = true;
            upd_offer(true);
        }
        static uint32_t usb_offered;        /* a USB drive plugged in later: its /usb/update/launcher.bin */
        if (offered && lx_usbdisk_generation() != usb_offered && !s_upd_box && !s_crash_box &&
            lv_screen_active() == s_home) {
            usb_offered = lx_usbdisk_generation();
            lx_usbdisk_info_t usb;
            lx_usbdisk_info(&usb);
            if (usb.mounted) upd_offer(false);
        }
        dim_tick();
        screenshot_tick();
        if (s_auto_state == 1) autostart_tick();
        else if (s_touch_wait_lift && esp_timer_get_time() < s_touch_quiet_until) lx_input_flush();
        else if (s_map_step >= 0) map_tick();
        else {
            poll_keys();
            poll_stick_navigation();
        }
        wifi_tick();
        bt_tick();
        if (lx_app_state() == LX_APP_IDLE) {            /* what an app's UI v5 hand-off left */
            char store_id[32], why[192];
            if (lx_app_take_store_request(store_id, sizeof(store_id))) store_open(store_id);
            else if (!s_crash_box && lx_app_take_handoff_error(why, sizeof(why))) {
                char text[256];
                snprintf(text, sizeof(text), "The app asked to start another app, which could not start:\n%s", why);
                upd_message(LV_SYMBOL_WARNING "  App not started", text);
            }
        }
        store_tick();
        setup_tick();
        if (store_updates() != s_badge_shown) badge_update();
        if (files_changed() != s_web_seen && lv_screen_active() == s_home &&
            lv_obj_get_child_count(lv_layer_top()) == 0) {            /* not under a menu or message */
            s_web_seen = files_changed();
            const app_entry_t *e = s_focused ? lv_obj_get_user_data(s_focused) : NULL;
            char keep[160] = "";
            if (e) snprintf(keep, sizeof(keep), "%s", e->path);
            home_view(keep[0] ? keep : NULL);
        }
        uint32_t wait = lv_timer_handler();
        if (s_back_draws && --s_back_draws == 0) s_touch_quiet_until = esp_timer_get_time() + BACK_QUIET_US;
        if (s_upd_online) upd_online_tick();
        else upd_bg_tick();
        if (s_c6_updating) c6_tick();
        if (s_upd_go) upd_install();
        if (s_launch[0]) {
            char path[160];
            snprintf(path, sizeof(path), "%s", s_launch);
            s_launch[0] = 0;
            if (s_launch_image) {
                void *image = s_launch_image;
                size_t image_len = s_launch_image_len;
                s_launch_image = NULL;
                s_launch_image_len = 0;
                char err[160];
                ESP_LOGI(TAG, "starting %s from verified PSRAM download", path);
                if (lx_app_launch_memory(path, image, image_len, 0, NULL, err, sizeof(err)) != ESP_OK) {
                    lv_obj_t *mb = lv_msgbox_create(NULL);
                    lv_msgbox_add_title(mb, "Cannot start the app");
                    lv_msgbox_add_text(mb, err);
                    lv_msgbox_add_close_button(mb);
                }
            } else {
                launch(path);
            }
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(wait < 5 ? 5 : wait > 20 ? 20 : wait));
    }
}

esp_err_t home_start(void)
{
    nvs_handle_t h;
    if (nvs_open("launcher", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "volume", &v) == ESP_OK) s_volume = v;
        if (nvs_get_u8(h, "bright", &v) == ESP_OK) s_brightness = v;
        if (nvs_get_u8(h, "devapps", &v) == ESP_OK) s_show_dev = v;
        if (nvs_get_u8(h, "battery", &v) == ESP_OK) s_bat_fitted = v;
        nvs_close(h);
    }

    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tc, &s_tsens) == ESP_OK) temperature_sensor_enable(s_tsens);
    else s_tsens = NULL;

    int w, h_px;
    lx_comp_display_size(&w, &h_px);
    size_t bytes = (size_t)w * h_px * 2;
    s_frame = heap_caps_aligned_alloc(LX_CACHE_LINE, bytes, MALLOC_CAP_SPIRAM);
    if (!s_frame) return ESP_ERR_NO_MEM;

    lv_init();
    lv_tick_set_cb(tick_ms);
    s_disp = lv_display_create(w, h_px);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_frame, NULL, bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_indev_t *touch = lv_indev_create();
    lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch, touch_read);
    mouse_cursor_create();

    s_dx = w - 800;
    s_dy = h_px - 480;
    autostart_load();                   /* Settings shows it */
    build_home();
    build_settings();
    store_build();
    if (s_clk_area) build_clock_screen();
    refresh_home();
    lv_screen_load(s_home);
    lv_timer_create(update_status, 1000, NULL);
    update_status(NULL);
    show_crash_notice();
    autostart_begin();
    setup_init();
    if (!s_auto_state && setup_wanted()) setup_open(0);

    xTaskCreatePinnedToCore(home_task, "home", 8192, NULL, 4, NULL, 0);
    ESP_LOGI(TAG, "home screen up, %d apps", s_ninstalled);
    return ESP_OK;
}
