/*
 * The Store: every app the launcher knows about, from the online catalogue
 * (lx_appstore: apps.json on the "apps" release) and from the card.
 *
 * Front page: categories on the left, the apps of the chosen one on the right
 * (icon, name, one line, Get / Update / Installed). An app's page: description,
 * version, size, Install / Update / Reinstall, Open and Remove. Installed lists
 * the card's apps, also the ones the catalogue doesn't have (copied by hand). Search (the pill at the top,
 * or a letter typed on a USB keyboard): the list shows the apps of every category whose name has the text.
 *
 * An installed app is updated where it is; a new one goes to the catalogue's
 * folder on SD, or on USB when SD is not mounted. Installs run one at a time from a queue, in the background, and the
 * home screen starts no app meanwhile. The catalogue is read once when Wi-Fi
 * first connects (for the update count on the Store tile) and again when the
 * Store is opened after a while. Without a network the Store opens on Installed.
 *
 * Game data: the catalogue's free data packs (Doom / Quake shareware, Tyrian 2.1, gngeo's data), unpacked
 * into a folder of the volume. The install queue takes apps and packs alike and is shared with the
 * first-start setup (store_queue_*, store.h); a failed item is marked and the queue goes on.
 */
#include "store.h"
#include "home_ui.h"
#include "bsp.h"
#include "lx_app.h"
#include "lx_appstore.h"
#include "lx_input.h"
#include "lx_net.h"
#include "lx_usbdisk.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ff.h"

static const char *TAG = "store";

/* Paths are capped on purpose; a longer one is cut, not overflowed */
#pragma GCC diagnostic ignored "-Wformat-truncation"

#define MAX_ITEMS    (LX_APPSTORE_MAX + LX_APPSTORE_DATA_MAX + 48)
#define NKEYS        (LX_APPSTORE_MAX + LX_APPSTORE_DATA_MAX)
#define DATA_KEY(d)  (LX_APPSTORE_MAX + (d))    /* queue key of data pack d; an app's is its catalogue index */
#define MAX_FAILS    3                          /* failures in a row: the rest of the queue is dropped */

enum { CAT_ALL, CAT_EMU, CAT_GAMES, CAT_TOOLS, CAT_PROD, CAT_EDU, CAT_DATA, CAT_COMMUNITY, CAT_INSTALLED, CAT_N };
#define CAT_LAST_KEY CAT_EDU        /* categories an app can name in the catalogue */
static const char *const k_cat_name[CAT_N] = {
    "All apps", "Emulators", "Games", "Tools", "Productivity", "Education", "Game data", "Community", "Installed",
};
static const char *const k_cat_symbol[CAT_N] = {
    LV_SYMBOL_LIST, LV_SYMBOL_VIDEO, LV_SYMBOL_PLAY, LV_SYMBOL_SETTINGS, LV_SYMBOL_EDIT, LV_SYMBOL_FILE,
    LV_SYMBOL_DRIVE, LV_SYMBOL_SHUFFLE, LV_SYMBOL_SD_CARD,
};
static const char *const k_cat_key[CAT_N] = { "", "emulators", "games", "tools", "productivity", "education" };

typedef struct {
    int cat;                    /* catalogue index, -1 = only on the card (or a data pack) */
    int data;                   /* data pack index, -1 = an app */
    bool have;                  /* data pack: on the card or a USB drive */
    uint8_t category;           /* CAT_EMU .. CAT_LAST_KEY; CAT_ALL = none given */
    bool community;
    char id[32];
    char name[32];
    char path[160];             /* the installed .papp, "" = not on the card */
    char version[16];           /* installed version */
    char icon[176];             /* "S:/sd/..." or "" */
} item_t;

static item_t *s_items;         /* MAX_ITEMS, in PSRAM */
static int s_nitems, s_updates;

/* Catalogue and installs. The Store keeps a copy of the catalogue, taken when a read
 * is done: lx_appstore's own list is rewritten while the next read runs. Its indices
 * are lx_appstore's, which install by index (no read runs during installs). */
static lx_appstore_app_t *s_cat;        /* LX_APPSTORE_MAX, in PSRAM */
static int s_ncat;
static bool s_cat_ok;                   /* the catalogue has been read */
static lx_appstore_data_t *s_dat;       /* LX_APPSTORE_DATA_MAX, in PSRAM: the data packs */
static int s_ndat;
static bool s_fetching, s_changed, s_streaming;
static bool s_cat_early;               /* this fetch's catalogue taken before its icons */
static bool s_fetch_failed;            /* the last catalogue read failed */
static int16_t s_queue[NKEYS];          /* keys: catalogue index or DATA_KEY(); int16_t: it is in internal RAM */
static int s_nqueue;
static int s_doing = -1;                /* key being installed */
static EXT_RAM_BSS_ATTR uint8_t s_result[NKEYS];   /* store_q_t of each key after it left the queue */
static int s_fails;                     /* failures in a row */
static char s_root_pref[16];            /* store_set_root(): volume for new installs, "" = SD first */
static char s_status_text[128];

/* Screens */
static lv_obj_t *s_scr, *s_back, *s_all, *s_status, *s_rail[CAT_N], *s_list;
static int s_tab = CAT_ALL;
static lv_obj_t *s_find, *s_ftext, *s_fkb;   /* search: the pill, its field, the on-screen keyboard */
static bool s_search;                   /* the list shows the search's matches, not a category */
#define FIND_KB_H 210
static char (*s_row_id)[32];            /* MAX_ITEMS: the app of each row in s_list */
static lv_obj_t **s_row_state;          /* MAX_ITEMS: its Get / Update / Installed label */
static int s_nrows;

static lv_obj_t *s_dscr, *s_dback, *s_dbody, *s_dget, *s_dopen, *s_dstream, *s_dremove, *s_dstate;
static char s_detail_id[32];            /* the app on the app page */
static lv_obj_t *s_confirm, *s_confirm_no, *s_confirm_yes;

static void list_show(void);
static void detail_show(void);

/* ── Items: the catalogue plus the card ────────────────────────────────── */

static uint8_t category_of(const char *key, const char *id)
{
    for (int c = CAT_EMU; c <= CAT_LAST_KEY; c++)
        if (strcmp(key, k_cat_key[c]) == 0) return c;
    if (strncmp(id, "emu.", 4) == 0) return CAT_EMU;            /* the project's id prefixes */
    if (strncmp(id, "game.", 5) == 0) return CAT_GAMES;
    if (strncmp(id, "tool.", 5) == 0) return CAT_TOOLS;
    return CAT_ALL;
}

/* By id; an app whose manifest can't be read goes by its name */
static item_t *item_by_id(const char *id)
{
    for (int i = 0; i < s_nitems; i++)
        if (strcmp(s_items[i].id[0] ? s_items[i].id : s_items[i].name, id) == 0) return &s_items[i];
    return NULL;
}

static item_t *item_by_cat(int cat)
{
    for (int i = 0; i < s_nitems; i++)
        if (s_items[i].cat == cat) return &s_items[i];
    return NULL;
}

static bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* Mount point of USB drive slot i ("/usb", "/usb1"..) */
static void usb_root(unsigned i, char *buf, size_t len)
{
    if (i == 0) snprintf(buf, len, "/usb");
    else snprintf(buf, len, "/usb%u", i);
}

static bool volume_mounted(const char *vol)
{
    if (strcmp(vol, "/sd") == 0) return bsp_sdcard_mounted();
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
        char r[8];
        usb_root(i, r, sizeof(r));
        lx_usbdisk_info_t usb;
        lx_usbdisk_info_at(i, &usb);
        if (usb.mounted && strcmp(vol, r) == 0) return true;
    }
    return false;
}

static bool app_storage(const char **root)
{
    static char pref_apps[24];
    if (s_root_pref[0] && volume_mounted(s_root_pref)) {
        snprintf(pref_apps, sizeof(pref_apps), "%s/apps", s_root_pref);
        if (root) *root = pref_apps;
        return true;
    }
    if (bsp_sdcard_mounted()) {
        if (root) *root = "/sd/apps";
        return true;
    }
    static char usb_apps[16];
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
        lx_usbdisk_info_t usb;
        lx_usbdisk_info_at(i, &usb);
        if (!usb.mounted) continue;
        if (i == 0) snprintf(usb_apps, sizeof(usb_apps), "/usb/apps");
        else snprintf(usb_apps, sizeof(usb_apps), "/usb%u/apps", i);
        if (root) *root = usb_apps;
        return true;
    }
    if (root) *root = NULL;
    return false;
}

/* The app in dir (one per directory); false if there is no .papp in it */
static bool card_app(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *fe;
    bool found = false;
    while ((fe = readdir(d))) {
        size_t n = strlen(fe->d_name);
        if (n < 6 || strcasecmp(fe->d_name + n - 5, ".papp") != 0) continue;
        found = true;
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", dir, fe->d_name);
        papp_manifest_t m;
        bool ok = lx_app_read_manifest(path, &m) == ESP_OK;
        item_t *it = ok ? item_by_id(m.id) : NULL;
        if (it && it->path[0]) it = NULL;                   /* a second copy: listed on its own */
        if (!it) {
            if (s_nitems >= MAX_ITEMS || (ok && (m.flags & PAPP_MF_HIDDEN) && !home_show_dev())) break;
            it = &s_items[s_nitems++];
            memset(it, 0, sizeof(*it));
            it->cat = -1;
            it->data = -1;
            if (ok) {
                snprintf(it->id, sizeof(it->id), "%s", m.id);
                snprintf(it->name, sizeof(it->name), "%s", m.name);
            } else {
                snprintf(it->name, sizeof(it->name), "%.*s", (int)(n - 5), fe->d_name);
            }
            it->category = category_of("", it->id);
        }
        snprintf(it->path, sizeof(it->path), "%s", path);
        snprintf(it->version, sizeof(it->version), "%s", ok ? m.version : "?");
        if (!it->icon[0]) {
            char icon[160];
            snprintf(icon, sizeof(icon), "%s/icon.png", dir);
            if (file_exists(icon)) snprintf(it->icon, sizeof(it->icon), "S:%s", icon);
        }
        break;
    }
    closedir(d);
    return found;
}

/* Apps are in /sd/apps/<dir> or /sd/apps/<folder>/<dir> */
static void card_scan(const char *root)
{
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' || de->d_type != DT_DIR) continue;
        char dir[128];
        snprintf(dir, sizeof(dir), "%s/%s", root, de->d_name);
        if (card_app(dir)) continue;
        DIR *sub = opendir(dir);                            /* a folder of apps */
        if (!sub) continue;
        struct dirent *se;
        while ((se = readdir(sub))) {
            if (se->d_name[0] == '.' || se->d_type != DT_DIR) continue;
            char inner[160];
            snprintf(inner, sizeof(inner), "%s/%s", dir, se->d_name);
            card_app(inner);
        }
        closedir(sub);
    }
    closedir(d);
}

static int item_cmp(const void *a, const void *b)
{
    return strcasecmp(((const item_t *)a)->name, ((const item_t *)b)->name);
}

static const lx_appstore_app_t *cat_app(int i)
{
    return i >= 0 && i < s_ncat ? &s_cat[i] : NULL;
}

static bool has_update(const item_t *it)
{
    return it->cat >= 0 && it->path[0] && lx_appstore_newer(cat_app(it->cat)->version, it->version);
}

static void items_refresh(void)
{
    if (!s_items) {
        s_items = heap_caps_calloc(MAX_ITEMS, sizeof(item_t), MALLOC_CAP_SPIRAM);
        s_row_id = heap_caps_calloc(MAX_ITEMS, 32, MALLOC_CAP_SPIRAM);
        s_row_state = heap_caps_calloc(MAX_ITEMS, sizeof(lv_obj_t *), MALLOC_CAP_SPIRAM);
        if (!s_items || !s_row_id || !s_row_state) abort();
    }
    s_nitems = 0;
    for (int i = 0; i < s_ncat && s_nitems < MAX_ITEMS; i++) {
        const lx_appstore_app_t *a = &s_cat[i];
        item_t *it = &s_items[s_nitems++];
        memset(it, 0, sizeof(*it));
        it->cat = i;
        it->data = -1;
        it->community = a->community;
        it->category = category_of(a->category, a->id);
        snprintf(it->id, sizeof(it->id), "%s", a->id);
        snprintf(it->name, sizeof(it->name), "%s", a->name);
        char icon[96];
        if (lx_appstore_icon_path(a, icon, sizeof(icon))[0] && file_exists(icon))
            snprintf(it->icon, sizeof(it->icon), "S:%s", icon);
    }
    for (int d = 0; d < s_ndat && s_nitems < MAX_ITEMS; d++) {
        item_t *it = &s_items[s_nitems++];
        memset(it, 0, sizeof(*it));
        it->cat = -1;
        it->data = d;
        it->category = CAT_DATA;
        snprintf(it->id, sizeof(it->id), "%s", s_dat[d].id);
        snprintf(it->name, sizeof(it->name), "%s", s_dat[d].name);
        for (int i = 0; i < s_ncat; i++) {          /* the game's icon */
            char icon[96];
            if (strcmp(s_cat[i].id, s_dat[d].app) == 0 && lx_appstore_icon_path(&s_cat[i], icon, sizeof(icon))[0] &&
                file_exists(icon)) snprintf(it->icon, sizeof(it->icon), "S:%s", icon);
        }
        it->have = bsp_sdcard_mounted() && lx_appstore_data_installed(&s_dat[d], "/sd");
        for (unsigned u = 0; u < LX_USBDISK_MAX_DEVICES && !it->have; u++) {
            lx_usbdisk_info_t usb;
            lx_usbdisk_info_at(u, &usb);
            char r[8];
            usb_root(u, r, sizeof(r));
            it->have = usb.mounted && lx_appstore_data_installed(&s_dat[d], r);
        }
    }
    card_scan("/sd/apps");
    for (unsigned i = 0; i < LX_USBDISK_MAX_DEVICES; i++) {
        lx_usbdisk_info_t usb;
        lx_usbdisk_info_at(i, &usb);
        if (!usb.mounted) continue;
        char root[16];
        if (i == 0) snprintf(root, sizeof(root), "/usb/apps");
        else snprintf(root, sizeof(root), "/usb%u/apps", i);
        card_scan(root);
    }
    qsort(s_items, s_nitems, sizeof(item_t), item_cmp);
    s_updates = 0;
    for (int i = 0; i < s_nitems; i++) s_updates += has_update(&s_items[i]);
}

/* ── Install queue ─────────────────────────────────────────────────────── */

static void redraw(void);

static bool queued(int key)
{
    for (int q = 0; q < s_nqueue; q++)
        if (s_queue[q] == key) return true;
    return false;
}

static const lx_appstore_data_t *key_data(int key)
{
    int d = key - LX_APPSTORE_MAX;
    return d >= 0 && d < s_ndat ? &s_dat[d] : NULL;
}

/* The name / id of what key installs */
static const char *key_name(int key)
{
    const lx_appstore_data_t *d = key_data(key);
    const lx_appstore_app_t *a = cat_app(key);
    return d ? d->name : a ? a->name : "?";
}

static const char *key_id(int key)
{
    const lx_appstore_data_t *d = key_data(key);
    const lx_appstore_app_t *a = cat_app(key);
    return d ? d->id : a ? a->id : "";
}

static int item_key(const item_t *it)
{
    return it->data >= 0 ? DATA_KEY(it->data) : it->cat;
}

static void queue_drop_all(void)
{
    for (int q = 0; q < s_nqueue; q++) s_result[s_queue[q]] = STORE_Q_FAILED;
    s_nqueue = 0;
}

static void install_next(void)
{
    if (s_doing >= 0 || !s_nqueue) return;
    int i = s_queue[0];
    memmove(s_queue, s_queue + 1, --s_nqueue * sizeof(s_queue[0]));
    const lx_appstore_app_t *a = cat_app(i);
    const item_t *it = item_by_cat(i);
    char papp[160], icon[160], ficon[160] = "";
    const char *root = NULL;
    if (!app_storage(&root)) {
        s_doing = -1;
        s_result[i] = STORE_Q_FAILED;
        queue_drop_all();
        snprintf(s_status_text, sizeof(s_status_text), "Mount an SD card or USB drive to install apps.");
        redraw();
        return;
    }
    const lx_appstore_data_t *d = key_data(i);
    if (d) {                                                /* a data pack: onto the apps' volume */
        char vol[16];
        snprintf(vol, sizeof(vol), "%.*s", (int)(strlen(root) - strlen("/apps")), root);
        s_doing = i;
        snprintf(s_status_text, sizeof(s_status_text), "Installing %s...", d->name);
        lx_appstore_install_data(i - LX_APPSTORE_MAX, vol);
        return;
    }
    if (!a) {                                               /* the catalogue changed under the queue */
        s_result[i] = STORE_Q_FAILED;
        install_next();
        return;
    }
    if (it && it->path[0]) {                                /* update in place */
        snprintf(papp, sizeof(papp), "%s", it->path);
        snprintf(icon, sizeof(icon), "%s", papp);
        char *slash = strrchr(icon, '/');
        snprintf(slash, sizeof(icon) - (slash - icon), "/icon.png");
    } else if (a->folder[0]) {
        snprintf(papp, sizeof(papp), "%s/%s/%s/%s", root, a->folder, a->dir, a->file);
        snprintf(icon, sizeof(icon), "%s/%s/%s/icon.png", root, a->folder, a->dir);
        snprintf(ficon, sizeof(ficon), "%s/%s/icon.png", root, a->folder);
    } else {
        snprintf(papp, sizeof(papp), "%s/%s/%s", root, a->dir, a->file);
        snprintf(icon, sizeof(icon), "%s/%s/icon.png", root, a->dir);
    }
    s_doing = i;
    snprintf(s_status_text, sizeof(s_status_text), "Installing %s...", a->name);
    lx_appstore_install(i, papp, icon, ficon[0] ? ficon : NULL);
}

static void install_add(int key)
{
    if (key < 0 || key >= NKEYS || key == s_doing || queued(key) || s_nqueue >= NKEYS) return;
    if (!s_nqueue && s_doing < 0) s_fails = 0;
    s_result[key] = STORE_Q_NONE;
    s_queue[s_nqueue++] = key;
    if (!s_fetching) install_next();    /* else when the fetch is done */
}

/* Copies the catalogue lx_appstore has read (DONE, or listed while the fetch runs) */
static void cat_take(void)
{
    if (!s_cat) s_cat = heap_caps_calloc(LX_APPSTORE_MAX, sizeof(lx_appstore_app_t), MALLOC_CAP_SPIRAM);
    if (!s_cat) abort();
    s_ncat = lx_appstore_count();
    for (int i = 0; i < s_ncat; i++) s_cat[i] = *lx_appstore_app(i);
    if (!s_dat) s_dat = heap_caps_calloc(LX_APPSTORE_DATA_MAX, sizeof(*s_dat), MALLOC_CAP_SPIRAM);
    if (!s_dat) abort();
    s_ndat = lx_appstore_data_count();
    for (int i = 0; i < s_ndat; i++) s_dat[i] = *lx_appstore_data(i);
    s_cat_ok = true;
}

static void fetch(void)
{
    s_fetching = true;
    snprintf(s_status_text, sizeof(s_status_text), "Reading the app list...");
    lx_appstore_fetch();
}

static bool idle(void)
{
    return !s_fetching && s_doing < 0 && !s_nqueue && lx_appstore_state() == LX_APPSTORE_IDLE;
}

/* ── Remove ────────────────────────────────────────────────────────────── */

/* The directory of an installed app, only under /sd/apps or a mounted USB apps root. */
static bool app_dir(const char *papp, char *dir, int len)
{
    const char *root = NULL;
    if (!strncmp(papp, "/sd/apps/", 9)) {
        root = "/sd/apps/";
    } else if (!strncmp(papp, "/usb", 4)) {
        const char *p = papp + 4;
        unsigned slot = 0;
        if (*p >= '1' && *p <= '3') slot = (unsigned)(*p++ - '0');
        if (*p == '/' && !strncmp(p, "/apps/", 6)) {
            static char usb_root[16];
            if (slot == 0) snprintf(usb_root, sizeof(usb_root), "/usb/apps/");
            else snprintf(usb_root, sizeof(usb_root), "/usb%u/apps/", slot);
            root = usb_root;
        }
    }
    if (!root || strstr(papp, "..")) return false;
    size_t rn = strlen(root);
    snprintf(dir, len, "%s", papp);
    char *slash = strrchr(dir, '/');
    if (!slash || slash <= dir + rn) return false;
    *slash = 0;
    const char *rel = dir + rn;
    const char *inner = strchr(rel, '/');
    if (!rel[0] || rel[0] == '.' || (inner && (strchr(inner + 1, '/') || !inner[1] || inner[1] == '.'))) return false;
    return true;
}

/* What POSIX calls can't do on SD: readdir may stop at entries it can't name,
 * and read-only directories need their FAT attributes cleared first. */
static bool ff_rm_dir(const char *path)
{
    if (strncmp(path, "/sd/", 4) != 0) return false;
    char fp[200], c[300];
    snprintf(fp, sizeof(fp), "0:%s", path + strlen("/sd"));
    FILINFO fi;
    FF_DIR d;
    if (f_opendir(&d, fp) == FR_OK) {
        for (int n = 0; n < 64 && f_readdir(&d, &fi) == FR_OK && fi.fname[0]; n++) {
            ESP_LOGW(TAG, "left in %s: \"%s\" (attr 0x%02x, %lu bytes)", path, fi.fname, fi.fattrib,
                     (unsigned long)fi.fsize);
            snprintf(c, sizeof(c), "%s/%s", fp, fi.fname);
            f_chmod(c, 0, AM_RDO);
            if (!(fi.fattrib & AM_DIR)) f_unlink(c);
        }
        f_closedir(&d);
    }
    FRESULT r = f_stat(fp, &fi);
    if (r == FR_OK && (fi.fattrib & AM_RDO)) {
        ESP_LOGW(TAG, "%s is read-only (attr 0x%02x)", path, fi.fattrib);
        f_chmod(fp, 0, AM_RDO);
    }
    r = f_unlink(fp);
    if (r != FR_OK) ESP_LOGW(TAG, "%s: FatFS error %d", path, r);
    return r == FR_OK;
}

static bool rm_tree(const char *path, int depth)
{
    struct stat st;
    if (stat(path, &st) != 0) return true;
    if (!S_ISDIR(st.st_mode)) return remove(path) == 0;
    if (depth > 6) return false;
    for (;;) {
        DIR *d = opendir(path);
        if (!d) return false;
        char child[256] = "";
        struct dirent *de;
        while ((de = readdir(d))) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            break;
        }
        closedir(d);                        /* never delete during readdir */
        if (!child[0]) break;
        if (!rm_tree(child, depth + 1)) return false;
    }
    if (rmdir(path) == 0) return true;
    return ff_rm_dir(path);
}

/* ── Front page ────────────────────────────────────────────────────────── */

static bool in_tab(const item_t *it, int tab)
{
    if (it->data >= 0) return tab == CAT_DATA;
    switch (tab) {
    case CAT_ALL: return true;
    case CAT_COMMUNITY: return it->community;
    case CAT_INSTALLED: return it->path[0] != 0;
    default: return it->category == tab;
    }
}

/* The state of an app as its row and page show it; true = an action (drawn as a button) */
static bool item_state(const item_t *it, char *buf, int len)
{
    int key = item_key(it);
    if (key >= 0 && key == s_doing) {
        snprintf(buf, len, s_streaming ? "Loading %d%%" : "%d%%",
                 lx_appstore_state() == LX_APPSTORE_BUSY ? lx_appstore_percent() : 0);
        return false;
    }
    if (key >= 0 && queued(key)) { snprintf(buf, len, "Waiting"); return false; }
    if (it->data >= 0) {
        snprintf(buf, len, it->have ? "Installed" : "Get");
        return !it->have;
    }
    /* Not installed: its page offers both, Install and Launch (from PSRAM, nothing written) */
    if (!it->path[0]) { snprintf(buf, len, "Get/Launch"); return true; }
    if (has_update(it)) { snprintf(buf, len, "Update"); return true; }
    snprintf(buf, len, it->cat >= 0 || !s_cat_ok ? "Installed" : "On the card");
    return false;
}

static void state_style(lv_obj_t *l, bool action)
{
    lv_obj_set_style_bg_opa(l, action ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(l, C_BLUE, 0);
    lv_obj_set_style_text_color(l, action ? C_TEXT : C_DIM, 0);
}

static void on_row(lv_event_t *ev)
{
    int k = (int)(intptr_t)lv_event_get_user_data(ev);
    if (k < 0 || k >= s_nrows) return;
    snprintf(s_detail_id, sizeof(s_detail_id), "%s", s_row_id[k]);
    detail_show();
}

static void search_end(void);

static void on_tab(lv_event_t *ev)
{
    s_tab = (int)(intptr_t)lv_event_get_user_data(ev);
    if (s_search) search_end();         /* a category ends the search */
    ui_focus_set(s_rail[s_tab]);        /* a tap moves the focus too, or the old one keeps its frame */
    list_show();
}

/* Back to the home screen. The rows and the app page are LVGL objects in internal RAM (about 2 KB a row),
 * rebuilt on every visit: freed here, or they would hold ~85 KB of the largest free piece until a restart and
 * apps that want a FAST region and an internal stack could no longer start (#50). */
static void leave(void)
{
    if (s_search) search_end();         /* the next visit starts on the categories */
    ui_focus_drop();                    /* the focus may be on a row */
    lv_obj_clean(s_list);
    s_nrows = 0;
    lv_obj_clean(s_dbody);
    s_dget = s_dopen = s_dstream = s_dremove = s_dstate = NULL;
    show_home();
}

static void on_back(lv_event_t *ev)
{
    leave();
}

static void on_all(lv_event_t *ev)
{
    if (!app_storage(NULL)) {
        snprintf(s_status_text, sizeof(s_status_text), "Mount an SD card or USB drive to install apps.");
        list_show();
        return;
    }
    /* Updates when there are any, otherwise every project app not on the card (a new card) */
    int n = 0;
    for (int i = 0; i < s_nitems; i++) {
        const item_t *it = &s_items[i];
        bool want = s_updates ? has_update(it) : it->cat >= 0 && !it->path[0] && !it->community;
        if (want && it->cat != s_doing && !queued(it->cat)) {
            install_add(it->cat);
            n++;
        }
    }
    if (!n && s_doing < 0)
        snprintf(s_status_text, sizeof(s_status_text), s_cat_ok ? "All installed apps are up to date." :
                 lx_net_has_wifi() ? "The app list is not loaded: connect to Wi-Fi in Settings." :
                 "The app list is not loaded: plug in an Ethernet cable.");
    list_show();
}

static lv_obj_t *note(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = ui_label(parent, &lv_font_montserrat_16, C_DIM, text);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(96));
    lv_obj_set_style_pad_all(l, 12, 0);
    return l;
}

static bool name_has(const char *name, const char *q)
{
    size_t n = strlen(q);
    if (!n) return true;
    for (const char *p = name; *p; p++)
        if (!strncasecmp(p, q, n)) return true;
    return false;
}

/* Rebuilds the front page, keeping the focus on the same app or button */
static void list_show(void)
{
    char keep_id[32] = "";
    lv_obj_t *keep = NULL;
    int keep_row = -1;
    lv_obj_t *f = ui_focus_get();
    if (lv_screen_active() == s_scr && f && !s_confirm) {
        if (lv_obj_get_parent(f) == s_list) {
            keep_row = lv_obj_get_index(f);
            if (keep_row < s_nrows) snprintf(keep_id, sizeof(keep_id), "%s", s_row_id[keep_row]);
        } else {
            keep = f;
        }
    } else if (lv_screen_active() == s_dscr) {
        snprintf(keep_id, sizeof(keep_id), "%s", s_detail_id);     /* back from its page */
    }
    ui_focus_drop();
    if (lv_screen_active() != s_scr) lv_screen_load(s_scr);

    for (int c = 0; c < CAT_N; c++) {
        lv_obj_t *b = s_rail[c];
        lv_obj_set_style_bg_opa(b, c == s_tab && !s_search ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        char buf[48];
        if (c == CAT_INSTALLED && s_updates)
            snprintf(buf, sizeof(buf), "%s  %s (%d)", k_cat_symbol[c], k_cat_name[c], s_updates);
        else
            snprintf(buf, sizeof(buf), "%s  %s", k_cat_symbol[c], k_cat_name[c]);
        lv_label_set_text(lv_obj_get_child(b, 0), buf);
    }

    lv_obj_clean(s_list);
    s_nrows = 0;
    int row_w = 582 + ui_dx() - 2 * 8 - 12;                 /* list padding, scrollbar */
    int missing = 0;
    for (int i = 0; i < s_nitems; i++) missing += s_items[i].cat >= 0 && !s_items[i].path[0] && !s_items[i].community;
    for (int k = 0; k < 2 * s_nitems; k++) {                /* apps with an update first */
        const item_t *it = &s_items[k % s_nitems];
        if (has_update(it) != (k < s_nitems) || s_nrows >= MAX_ITEMS) continue;
        if (s_search ? !name_has(it->name, lv_textarea_get_text(s_ftext)) : !in_tab(it, s_tab)) continue;
        lv_obj_t *b = lv_obj_create(s_list);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, row_w, 74);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        ui_focus_style(b, 12);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_FOCUSED);
        lv_obj_set_style_bg_color(b, C_FOCUS, LV_STATE_FOCUSED);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(b, C_FOCUS, LV_STATE_PRESSED);
        lv_obj_t *ic = ui_icon(b, it->icon, it->id[0] ? it->id : it->name, it->name, 56);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 8, 0);

        char state[24];
        bool action = item_state(it, state, sizeof(state));
        lv_obj_t *st = ui_label(b, &lv_font_montserrat_16, C_DIM, state);
        lv_obj_set_style_pad_hor(st, 16, 0);
        lv_obj_set_style_pad_ver(st, 7, 0);
        lv_obj_set_style_radius(st, 16, 0);
        state_style(st, action);
        lv_obj_align(st, LV_ALIGN_RIGHT_MID, -10, 0);

        int text_w = row_w - 80 - 140;
        lv_obj_t *n = ui_label(b, &lv_font_montserrat_20, C_TEXT, it->name);
        lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
        lv_obj_set_size(n, text_w, 26);                     /* one line, cut with ... */
        lv_obj_set_pos(n, 78, 11);
        char line[160];
        const lx_appstore_app_t *a = it->cat >= 0 ? cat_app(it->cat) : NULL;
        if (it->data >= 0)
            snprintf(line, sizeof(line), "%s", s_dat[it->data].description[0] ? s_dat[it->data].description :
                     "Free game data");
        else if (a && a->community)
            snprintf(line, sizeof(line), "By %s.  %s", a->author[0] ? a->author : "?", a->description);
        else if (a && a->description[0])
            snprintf(line, sizeof(line), "%s", a->description);
        else if (a)
            snprintf(line, sizeof(line), "Version %s", a->version);
        else
            snprintf(line, sizeof(line), s_cat_ok ? "Copied to the card, not in the Store. Version %s" :
                     "Version %s", it->version);       /* not known before the list is read */
        lv_obj_t *d = ui_label(b, &lv_font_montserrat_14, C_DIM, line);
        lv_label_set_long_mode(d, LV_LABEL_LONG_DOT);
        lv_obj_set_size(d, text_w, 18);
        lv_obj_set_pos(d, 78, 42);

        lv_obj_add_event_cb(b, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)s_nrows);
        snprintf(s_row_id[s_nrows], 32, "%s", it->id[0] ? it->id : it->name);
        s_row_state[s_nrows] = st;
        s_nrows++;
    }
    if (s_search && !s_nrows)
        note(s_list, s_cat_ok ? "No app matches." : "No app matches. The app list is not loaded: only the apps "
             "on the card are searched.");
    else if (s_search)
        ;
    else if (!s_cat_ok && s_tab != CAT_INSTALLED)
        note(s_list, s_fetching ? "Reading the app list..." :
             lx_net_state() == LX_NET_CONNECTED ? "The app list could not be read. Open the Store again to retry." :
             lx_net_has_wifi() ? "Connect to Wi-Fi (Settings, Wi-Fi) to see the apps online. Installed shows the apps on the card." :
             "Plug in an Ethernet cable to see the apps online. Installed shows the apps on the card.");
    else if (!s_nrows && (s_tab == CAT_PROD || s_tab == CAT_EDU))
        note(s_list, "No apps here yet.\n\nMade one? Share it: see \"Sharing your app\" in the launcher's README on GitHub.");
    else if (!s_nrows && s_tab == CAT_DATA)
        note(s_list, "No game data in the Store yet.");
    else if (!s_nrows && s_tab == CAT_COMMUNITY)
        note(s_list, "No community apps yet.\n\nMade one? Share it: see \"Sharing your app\" in the launcher's README on GitHub.");
    else if (!s_nrows)
        note(s_list, s_tab == CAT_INSTALLED ? "No apps on the card yet." : "No apps here yet.");

    char buf[40];
    bool storage_mounted = app_storage(NULL);
    if (!storage_mounted) snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Storage required");
    else if (s_updates) snprintf(buf, sizeof(buf), LV_SYMBOL_REFRESH " Update all (%d)", s_updates);
    else if (s_cat_ok && missing) snprintf(buf, sizeof(buf), LV_SYMBOL_DOWNLOAD " Install all (%d)", missing);
    else snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Up to date");
    lv_label_set_text(lv_obj_get_child(s_all, 0), buf);
    if (storage_mounted) {
        lv_obj_clear_state(s_all, LV_STATE_DISABLED);
        lv_obj_set_style_bg_color(s_all, C_BLUE, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(s_all, 0), C_TEXT, 0);
    } else {
        lv_obj_add_state(s_all, LV_STATE_DISABLED);
        lv_obj_set_style_bg_color(s_all, C_PANEL, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(s_all, 0), C_DIM, 0);
    }
    lv_label_set_text(s_status, s_status_text);

    ui_focus_clear();
    ui_focus_add(s_back);
    if (!s_search) ui_focus_add(s_find);
    if (s_search && keep != s_back && keep != s_all) keep = NULL;   /* the first match, for Enter */
    if (storage_mounted) ui_focus_add(s_all);
    for (int c = 0; c < CAT_N; c++) ui_focus_add(s_rail[c]);
    for (int k = 0; k < s_nrows; k++) ui_focus_add(lv_obj_get_child(s_list, k));
    lv_obj_t *to = NULL;
    for (int k = 0; keep_id[0] && k < s_nrows; k++)
        if (strcmp(s_row_id[k], keep_id) == 0) to = lv_obj_get_child(s_list, k);
    if (!to && keep_row >= 0 && s_nrows) to = lv_obj_get_child(s_list, keep_row < s_nrows ? keep_row : s_nrows - 1);
    if (!to && keep) to = keep;
    if (s_search && !to) to = s_nrows ? lv_obj_get_child(s_list, 0) : s_find;   /* Enter opens the first match */
    if (!to) to = s_rail[s_tab];
    ui_focus_set(to);
}

/* ── Search ── */

static bool search_kb_shown(void) { return s_fkb && !lv_obj_has_flag(s_fkb, LV_OBJ_FLAG_HIDDEN); }

/* The on-screen keyboard over the lower part (none while a real keyboard is attached) */
static void search_kb(bool show)
{
    show = show && !lx_input_keyboard_attached();
    if (show) lv_obj_remove_flag(s_fkb, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_fkb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_height(s_list, 396 + ui_dy() - (show ? FIND_KB_H - 12 : 0));
}

static void search_open(const char *text)
{
    s_search = true;
    lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_find, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_ftext, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_text(s_ftext, text);
    lv_obj_add_state(s_ftext, LV_STATE_FOCUSED);   /* the caret shows */
    search_kb(true);
    list_show();
}

/* The pill and the status line back; the list is not rebuilt here */
static void search_end(void)
{
    s_search = false;
    lv_obj_add_flag(s_ftext, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_find, LV_OBJ_FLAG_HIDDEN);
    search_kb(false);
}

static void search_close(void)
{
    search_end();
    lv_obj_t *f = ui_focus_get();
    list_show();
    if (!f || lv_obj_get_parent(f) == s_list) ui_focus_set(s_find);
}

static void on_find(lv_event_t *ev)       { if (!s_search) search_open(""); }
static void on_ftext_click(lv_event_t *ev) { if (s_search && !search_kb_shown()) { search_kb(true); list_show(); } }
static void on_ftext_changed(lv_event_t *ev) { if (s_search) list_show(); }

static void on_fkb(lv_event_t *ev)
{
    if (lv_event_get_code(ev) == LV_EVENT_CANCEL) {
        search_close();
        return;
    }
    search_kb(false);                   /* OK: the matches get the whole list, the first focused */
    list_show();
}

lv_obj_t *store_keyboard(void)
{
    return s_scr && lv_screen_active() == s_scr && s_search && search_kb_shown() && !s_confirm ? s_fkb : NULL;
}

bool store_key(int code, int text)
{
    if (!s_scr || lv_screen_active() != s_scr || s_confirm || lv_obj_get_child_count(lv_layer_top())) return false;
    if (!s_search) {
        if (!isalnum(text)) return false;
        char first[2] = { (char)text, 0 };      /* a letter starts a search */
        search_open(first);
        return true;
    }
    if (code == 0x2A) {                         /* Backspace */
        lv_textarea_delete_char(s_ftext);
        return true;
    }
    if (code == 0x28 || code == 0x58 || code == 0x29) return false;     /* Enter opens, Esc goes back */
    if (text >= 32 && text < 127) {
        lv_textarea_add_char(s_ftext, (char)text);
        return true;
    }
    return false;
}

static lv_obj_t *rail_button(lv_obj_t *parent, int y, int h, int c)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, 0, y);
    lv_obj_set_size(b, lv_pct(100), h);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    ui_focus_style(b, 10);
    lv_obj_set_style_bg_color(b, C_BLUE, 0);
    lv_obj_set_style_bg_color(b, C_FOCUS, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_16, C_TEXT, k_cat_name[c]);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_add_event_cb(b, on_tab, LV_EVENT_CLICKED, (void *)(intptr_t)c);
    return b;
}

/* ── App page ──────────────────────────────────────────────────────────── */

static void on_detail_back(lv_event_t *ev)
{
    list_show();
}

static void on_get(lv_event_t *ev)
{
    item_t *it = item_by_id(s_detail_id);
    int key = it ? item_key(it) : -1;
    if (key < 0 || key == s_doing || queued(key)) return;
    install_add(key);
    detail_show();
}

static void on_open(lv_event_t *ev)
{
    item_t *it = item_by_id(s_detail_id);
    if (it && it->path[0]) home_launch(it->path);
}

static void on_stream(lv_event_t *ev)
{
    item_t *it = item_by_id(s_detail_id);
    if (!it || it->cat < 0 || s_doing >= 0 || s_streaming || s_nqueue || s_fetching ||
        lx_appstore_state() != LX_APPSTORE_IDLE) return;
    s_doing = it->cat;
    s_streaming = true;
    snprintf(s_status_text, sizeof(s_status_text), "Loading %s into PSRAM...", it->name);
    lx_appstore_stream(it->cat);
    detail_show();
}

static void confirm_close(void)
{
    if (!s_confirm) return;
    lv_msgbox_close(s_confirm);
    s_confirm = s_confirm_no = s_confirm_yes = NULL;
}

static void on_remove_yes(lv_event_t *ev)
{
    confirm_close();
    item_t *it = item_by_id(s_detail_id);
    char dir[160];
    if (!it || !it->path[0] || !app_dir(it->path, dir, sizeof(dir)) || s_doing >= 0) {
        detail_show();
        return;
    }
    char name[32];
    snprintf(name, sizeof(name), "%s", it->name);
    bool ok = rm_tree(dir, 0);
    ESP_LOGI(TAG, "removed %s: %s", dir, ok ? "ok" : "failed");
    s_changed = true;
    snprintf(s_status_text, sizeof(s_status_text), ok ? "%s removed" : "%s: some files could not be removed", name);
    items_refresh();
    if (item_by_id(s_detail_id)) detail_show();     /* still in the catalogue */
    else list_show();
    if (!ok) ui_message("Remove", "Some of its files could not be removed. Use the Files app to see what is left.");
}

bool store_app_dir(const char *papp, char *dir, int len)
{
    return papp && app_dir(papp, dir, len);
}

int store_remove_app(const char *papp)
{
    char dir[160];
    if (!store_app_dir(papp, dir, sizeof(dir)) || s_doing >= 0 || s_nqueue) return -1;
    bool ok = rm_tree(dir, 0);
    ESP_LOGI(TAG, "removed %s from the home screen: %s", dir, ok ? "ok" : "failed");
    s_changed = true;
    if (s_items) items_refresh();
    return ok ? 1 : 0;
}

static void on_remove_no(lv_event_t *ev)
{
    confirm_close();
    detail_show();
}

static void on_remove(lv_event_t *ev)
{
    item_t *it = item_by_id(s_detail_id);
    char dir[160], text[300];
    if (!it || !it->path[0]) return;
    if (!app_dir(it->path, dir, sizeof(dir))) {
        ui_message("Remove", "This app is not in an app directory of its own, so the Store leaves it alone.");
        return;
    }
    if (s_doing >= 0) {
        ui_message("Remove", "An app is being installed. Try again when it is done.");
        return;
    }
    snprintf(text, sizeof(text), "This deletes %s and everything in it.\n"
             "ROMs and saves kept elsewhere on the card stay.", dir);
    ui_focus_drop();
    s_confirm = lv_msgbox_create(NULL);
    char title[48];
    snprintf(title, sizeof(title), "Remove %s?", it->name);
    lv_msgbox_add_title(s_confirm, title);
    lv_msgbox_add_text(s_confirm, text);
    lv_obj_set_width(s_confirm, 520);
    s_confirm_no = lv_msgbox_add_footer_button(s_confirm, "Cancel");
    s_confirm_yes = lv_msgbox_add_footer_button(s_confirm, "Remove");
    lv_obj_set_style_bg_color(s_confirm_yes, C_RED, 0);
    lv_obj_add_event_cb(s_confirm_no, on_remove_no, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_confirm_yes, on_remove_yes, LV_EVENT_CLICKED, NULL);
    ui_focus_clear();
    ui_focus_add(s_confirm_no);
    ui_focus_add(s_confirm_yes);
    ui_focus_set(s_confirm_no);
}

static void size_text(long size, char *buf, int len)
{
    if (size >= 1000000) snprintf(buf, len, "%.1f MB", size / 1e6);
    else snprintf(buf, len, "%ld KB", (size + 999) / 1000);
}

/* The page of a data pack: what it is, for which app, where it goes; Install while it isn't there */
static void data_detail(const item_t *it)
{
    const lx_appstore_data_t *d = &s_dat[it->data];
    int w = 752 + ui_dx();
    item_t *app = d->app[0] ? item_by_id(d->app) : NULL;
    lv_obj_t *ic = ui_icon(s_dbody, it->icon, d->app[0] ? d->app : d->id, it->name, 96);
    lv_obj_set_pos(ic, 0, 0);
    lv_obj_t *n = ui_label(s_dbody, &lv_font_montserrat_28, C_TEXT, it->name);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    lv_obj_set_size(n, w - 120, 36);
    lv_obj_set_pos(n, 116, 4);
    char buf[200], size[16], un[16];
    size_text(d->size, size, sizeof(size));
    size_text(d->unpacked, un, sizeof(un));
    snprintf(buf, sizeof(buf), "Game data   " LV_SYMBOL_RIGHT "  version %s,  %s (%s on the card)%s%s", d->version, size,
             un, app ? ",  for " : "", app ? app->name : "");
    lv_obj_t *m = ui_label(s_dbody, &lv_font_montserrat_16, C_ACCENT, buf);
    lv_obj_set_pos(m, 118, 46);
    lv_obj_t *t = ui_label(s_dbody, &lv_font_montserrat_20, C_TEXT, d->description[0] ? d->description :
                           "Free game data.");
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(t, w);
    lv_obj_set_pos(t, 0, 124);
    const char *root = NULL;
    if (it->have) snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD "  Installed in %s. Files there are never replaced.",
                           d->folder);
    else if (app_storage(&root)) snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD "  Not installed. It goes to %.*s/%s.",
                                          (int)(strlen(root) - 5), root, d->folder);
    else snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING "  Mount an SD card or USB drive to install it.");
    lv_obj_t *inst = ui_label(s_dbody, &lv_font_montserrat_16, C_DIM, buf);
    lv_label_set_long_mode(inst, LV_LABEL_LONG_DOT);
    lv_obj_set_size(inst, w, 22);
    lv_obj_set_pos(inst, 0, 250 + ui_dy() / 2);

    int by = 334 + ui_dy(), key = item_key(it);
    bool busy = key == s_doing || queued(key);
    if (!it->have && !busy && root) s_dget = ui_button(s_dbody, 0, by, 260, LV_SYMBOL_DOWNLOAD " Install", on_get);
    s_dstate = ui_label(s_dbody, &lv_font_montserrat_20, C_ACCENT, "");
    lv_obj_set_pos(s_dstate, s_dget ? 282 : 6, by + 10);
    if (key == s_doing) {
        item_state(it, size, sizeof(size));
        snprintf(buf, sizeof(buf), "Installing... %s", size);
        lv_label_set_text(s_dstate, buf);
    } else if (queued(key)) {
        lv_label_set_text(s_dstate, "Waiting to install");
    }
    ui_focus_clear();
    ui_focus_add(s_dback);
    if (s_dget) ui_focus_add(s_dget);
    ui_focus_set(s_dget ? s_dget : s_dback);
}

/* Fills the app page of s_detail_id; back to the front page when it is gone */
static void detail_show(void)
{
    item_t *it = item_by_id(s_detail_id);
    if (!it) {
        list_show();
        return;
    }
    lv_obj_t *keep = lv_screen_active() == s_dscr ? ui_focus_get() : NULL;
    ui_focus_drop();
    if (lv_screen_active() != s_dscr) lv_screen_load(s_dscr);
    lv_obj_clean(s_dbody);
    s_dget = s_dopen = s_dstream = s_dremove = NULL;
    if (it->data >= 0) {
        data_detail(it);
        return;
    }
    const lx_appstore_app_t *a = it->cat >= 0 ? cat_app(it->cat) : NULL;
    int w = 752 + ui_dx();

    lv_obj_t *ic = ui_icon(s_dbody, it->icon, it->id[0] ? it->id : it->name, it->name, 96);
    lv_obj_set_pos(ic, 0, 0);
    lv_obj_t *n = ui_label(s_dbody, &lv_font_montserrat_28, C_TEXT, it->name);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
    lv_obj_set_size(n, w - 120, 36);
    lv_obj_set_pos(n, 116, 4);

    char buf[320], size[16] = "";
    const char *cat = it->category != CAT_ALL ? k_cat_name[it->category] : it->community ? "Community" : "App";
    if (a) {
        char codec[32] = "";
        long cb = lx_appstore_codec_bytes(a);           /* installed with it */
        size_text(a->size, size, sizeof(size));
        if (cb) {
            size_text(cb, codec + 3, sizeof(codec) - 13);
            memcpy(codec, " + ", 3);
            strcat(codec, " codec");
        }
        snprintf(buf, sizeof(buf), "%s%s   " LV_SYMBOL_RIGHT "  version %s,  %s%s", cat,
                 a->community && it->category != CAT_ALL ? ", community" : "", a->version, size, codec);
    } else {
        snprintf(buf, sizeof(buf), "%s   " LV_SYMBOL_RIGHT "  version %s%s", cat, it->version,
                 s_cat_ok ? ",  not in the Store" : "");
    }
    lv_obj_t *m = ui_label(s_dbody, &lv_font_montserrat_16, C_ACCENT, buf);
    lv_obj_set_pos(m, 118, 46);
    int y = 74;
    if (a && a->community) {                    /* shared without source: say so before installing */
        snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " By %s. A community app, not reviewed: like any app, "
                 "it can change anything on the card.", a->author[0] ? a->author : "?");
        lv_obj_t *c = ui_label(s_dbody, &lv_font_montserrat_14, C_ORANGE, buf);
        lv_label_set_long_mode(c, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(c, w - 120);
        lv_obj_set_pos(c, 118, y);
    }

    lv_obj_t *d = ui_label(s_dbody, &lv_font_montserrat_20, C_TEXT,
                           a && a->description[0] ? a->description :
                           a ? "No description." :
                           !s_cat_ok ? "The app list is not loaded yet (it needs Wi-Fi), so updates for this app are not known." :
                           "This app was copied to the card by hand: the Store has no "
                           "version of it, so it can only be opened or removed here.");
    lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(d, w);
    lv_obj_set_pos(d, 0, 124);

    if (it->path[0]) {
        char dir[160];
        snprintf(dir, sizeof(dir), "%s", it->path);
        char *slash = strrchr(dir, '/');
        if (slash) *slash = 0;
        snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD "  Installed: version %s, in %s", it->version, dir);
    } else if (a) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD "  Not installed. It goes to %s.",
                 a->folder[0] ? a->folder : "the main page");
    }
    lv_obj_t *inst = ui_label(s_dbody, &lv_font_montserrat_16, C_DIM, buf);
    lv_label_set_long_mode(inst, LV_LABEL_LONG_DOT);
    lv_obj_set_size(inst, w, 22);
    lv_obj_set_pos(inst, 0, 250 + ui_dy() / 2);

    const char *install_root = NULL;
    if (a && !bsp_sdcard_mounted() && app_storage(&install_root) &&
        install_root && !strncmp(install_root, "/usb", 4)) {
        lv_obj_t *warning = ui_label(s_dbody, &lv_font_montserrat_14, C_ORANGE,
                                     LV_SYMBOL_WARNING " No SD card: apps that save data/settings under /sd may not persist it.");
        lv_label_set_long_mode(warning, LV_LABEL_LONG_DOT);
        lv_obj_set_size(warning, w, 22);
        lv_obj_set_pos(warning, 0, 278 + ui_dy() / 2);
    }

    /* Buttons along the bottom of the page */
    int by = 334 + ui_dy();
    int bx = 0;
    char state[24];
    item_state(it, state, sizeof(state));
    bool busy = it->cat >= 0 && (it->cat == s_doing || queued(it->cat) || s_nqueue);
    /* Keep catalogue launch available even when a local SD copy exists. The
     * Store's Launch action deliberately streams the catalogue build into
     * PSRAM, which is useful for testing a newer build without replacing the
     * installed copy. */
    if (a && !busy) {
        s_dstream = ui_button(s_dbody, bx, by, 220, LV_SYMBOL_PLAY " Launch", on_stream);
        bx += 236;
    }
    if (a && !busy) {
        const char *verb = !it->path[0] ? LV_SYMBOL_DOWNLOAD " Install" :
                           has_update(it) ? LV_SYMBOL_REFRESH " Update" : LV_SYMBOL_REFRESH " Reinstall";
        if (has_update(it)) {
            snprintf(buf, sizeof(buf), "%s to %s", verb, a->version);
            verb = buf;
        }
        s_dget = ui_button(s_dbody, bx, by, 260, verb, on_get);
        bx += 276;
    }
    if (it->path[0] && !busy) {
        s_dopen = ui_button(s_dbody, bx, by, 150, LV_SYMBOL_PLAY " Open", on_open);
        bx += 166;
        s_dremove = ui_button(s_dbody, bx, by, 160, LV_SYMBOL_TRASH " Remove", on_remove);
        lv_obj_set_style_bg_color(s_dremove, C_RED, 0);
        bx += 176;
    }
    s_dstate = ui_label(s_dbody, &lv_font_montserrat_20, C_ACCENT, "");
    lv_obj_set_pos(s_dstate, bx + 6, by + 10);
    if (it->cat >= 0 && it->cat == s_doing) {
        snprintf(buf, sizeof(buf), s_streaming ? "Loading into PSRAM... %s" : "Installing... %s", state);
        lv_label_set_text(s_dstate, buf);
    } else if (it->cat >= 0 && queued(it->cat)) {
        lv_label_set_text(s_dstate, "Waiting to install");
    }

    ui_focus_clear();
    ui_focus_add(s_dback);
    if (s_dget) ui_focus_add(s_dget);
    if (s_dopen) ui_focus_add(s_dopen);
    if (s_dstream) ui_focus_add(s_dstream);
    if (s_dremove) ui_focus_add(s_dremove);
    /* The buttons are new objects: Back stays focused when it was chosen over them;
     * after an install (no buttons meanwhile) the focus goes to Open */
    static bool had_buttons;
    lv_obj_t *to = s_dstream ? s_dstream :
                   s_dget && (!it->path[0] || has_update(it)) ? s_dget :
                   s_dopen ? s_dopen : s_dget ? s_dget : s_dback;
    if (keep == s_dback && had_buttons) to = s_dback;
    had_buttons = s_dget || s_dopen || s_dstream;
    ui_focus_set(to);
}

/* ── Building, ticking ─────────────────────────────────────────────────── */

void store_build(void)
{
    int dx = ui_dx(), dy = ui_dy();
    s_scr = ui_screen();
    s_back = ui_button(s_scr, 16, 14, 56, LV_SYMBOL_LEFT, on_back);
    lv_obj_t *t = ui_label(s_scr, &lv_font_montserrat_28, C_TEXT, "Store");
    lv_obj_set_pos(t, 92, 20);
    s_find = ui_button(s_scr, 184, 14, 150, "Search", on_find);
    lv_obj_set_style_pad_left(lv_obj_get_child(s_find, 0), 24, 0);   /* room for the magnifier */
    lv_obj_t *lens = lv_obj_create(s_find);     /* magnifier, as the home screen's: a ring and a handle */
    lv_obj_remove_style_all(lens);
    lv_obj_remove_flag(lens, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(lens, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_align(lens, LV_ALIGN_LEFT_MID, 0, -3);
    lv_obj_set_size(lens, 14, 14);
    lv_obj_set_style_radius(lens, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(lens, 2, 0);
    lv_obj_set_style_border_color(lens, C_TEXT, 0);
    static const lv_point_precise_t handle[] = { { 0, 0 }, { 5, 5 } };
    lv_obj_t *hl = lv_line_create(s_find);
    lv_line_set_points(hl, handle, 2);
    lv_obj_add_flag(hl, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_align(hl, LV_ALIGN_LEFT_MID, 12, 7);
    lv_obj_set_style_line_width(hl, 3, 0);
    lv_obj_set_style_line_rounded(hl, true, 0);
    lv_obj_set_style_line_color(hl, C_TEXT, 0);
    s_status = ui_label(s_scr, &lv_font_montserrat_16, C_DIM, "");
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_status, 200 + dx, 20);
    lv_obj_set_pos(s_status, 346, 28);
    s_all = ui_button(s_scr, 554 + dx, 14, 230, "", on_all);
    s_ftext = lv_textarea_create(s_scr);        /* search field, over the pill and the status line */
    lv_obj_set_pos(s_ftext, 184, 10);
    lv_obj_set_size(s_ftext, 362 + dx, 52);
    lv_textarea_set_one_line(s_ftext, true);
    lv_textarea_set_max_length(s_ftext, 31);
    lv_textarea_set_placeholder_text(s_ftext, "Search the Store");
    lv_obj_set_style_text_font(s_ftext, &lv_font_montserrat_24, 0);
    lv_textarea_set_cursor_click_pos(s_ftext, true);
    lv_obj_add_event_cb(s_ftext, on_ftext_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_ftext, on_ftext_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_ftext, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *rail = ui_panel(s_scr, 16, 72, 176, 396 + dy, 14);
    lv_obj_set_style_pad_all(rail, 6, 0);
    int step = dy >= 40 ? 50 : 42;      /* 9 rows fit the 480-high screen too */
    for (int c = 0; c < CAT_N; c++)     /* a small gap above Community and above Installed */
        s_rail[c] = rail_button(rail, c * step + (c >= CAT_COMMUNITY) * 4 + (c >= CAT_INSTALLED) * 4,
                                step >= 46 ? 42 : step - 4, c);

    s_list = lv_obj_create(s_scr);
    lv_obj_set_pos(s_list, 202, 72);
    lv_obj_set_size(s_list, 582 + dx, 396 + dy);
    lv_obj_set_style_bg_color(s_list, C_PANEL, 0);
    lv_obj_set_style_border_color(s_list, C_BORDER, 0);
    lv_obj_set_style_radius(s_list, 14, 0);
    lv_obj_set_style_pad_all(s_list, 8, 0);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

    s_fkb = lv_keyboard_create(s_scr);
    lv_obj_set_size(s_fkb, 800 + dx, FIND_KB_H);
    lv_obj_align(s_fkb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(s_fkb, &lv_font_montserrat_24, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_fkb, C_ACCENT, LV_PART_ITEMS | LV_STATE_FOCUSED);   /* the pad's key */
    lv_obj_set_style_text_color(s_fkb, C_BG_TOP, LV_PART_ITEMS | LV_STATE_FOCUSED);
    lv_keyboard_set_textarea(s_fkb, s_ftext);
    lv_obj_add_event_cb(s_fkb, on_fkb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_fkb, on_fkb, LV_EVENT_CANCEL, NULL);
    lv_obj_add_flag(s_fkb, LV_OBJ_FLAG_HIDDEN);

    s_dscr = ui_screen();
    s_dback = ui_button(s_dscr, 16, 14, 56, LV_SYMBOL_LEFT, on_detail_back);
    lv_obj_t *dt = ui_label(s_dscr, &lv_font_montserrat_28, C_TEXT, "Store");
    lv_obj_set_pos(dt, 92, 20);
    s_dbody = lv_obj_create(s_dscr);
    lv_obj_remove_style_all(s_dbody);
    lv_obj_set_pos(s_dbody, 24, 80);
    lv_obj_set_size(s_dbody, 752 + dx, 386 + dy);
    lv_obj_remove_flag(s_dbody, LV_OBJ_FLAG_SCROLLABLE);
}

void store_open(const char *id)
{
    bool online = lx_net_state() == LX_NET_CONNECTED;
    if (online && idle()) fetch();      /* every time: an app published a minute ago shows up */
    else if (!online && idle() && !s_cat_ok)
        snprintf(s_status_text, sizeof(s_status_text), LV_SYMBOL_WARNING " Offline: apps on the card only");
    items_refresh();
    if (!s_cat_ok && !s_fetching && !id) s_tab = CAT_INSTALLED;
    if (id && item_by_id(id)) {
        snprintf(s_detail_id, sizeof(s_detail_id), "%s", id);
        detail_show();
        return;
    }
    ui_focus_drop();                    /* the focus starts on the chosen category */
    lv_screen_load(s_scr);
    list_show();
}

bool store_back(void)
{
    if (s_confirm) {
        confirm_close();
        detail_show();
        return true;
    }
    if (lv_screen_active() == s_dscr) {
        list_show();
        return true;
    }
    if (lv_screen_active() == s_scr && s_search) {
        if (search_kb_shown()) {        /* first B: the keyboard goes, the matches stay */
            search_kb(false);
            list_show();
        } else {
            search_close();
        }
        return true;
    }
    if (lv_screen_active() == s_scr) {
        leave();
        return true;
    }
    return false;
}

bool store_focus(void)
{
    if (lv_screen_active() == s_dscr) detail_show();
    else if (lv_screen_active() == s_scr) list_show();
    else return false;
    return true;
}

bool store_installing(void)     { return s_doing >= 0 || s_nqueue; }

/* ── The queue for other screens (setup) ───────────────────────────────── */

bool store_catalogue_ready(void)  { return s_cat_ok; }
bool store_queue_busy(void)       { return s_doing >= 0 || s_nqueue; }

static int key_of(const char *id)
{
    for (int i = 0; i < s_ncat; i++)
        if (strcmp(s_cat[i].id, id) == 0) return i;
    for (int d = 0; d < s_ndat; d++)
        if (strcmp(s_dat[d].id, id) == 0) return DATA_KEY(d);
    return -1;
}

bool store_queue_add(const char *id)
{
    int key = s_cat_ok && id ? key_of(id) : -1;
    if (key < 0 || s_streaming) return false;
    if (!s_items) items_refresh();      /* an installed app is updated where it is */
    install_add(key);
    return true;
}

store_q_t store_queue_state(const char *id, int *percent)
{
    int key = s_cat_ok && id ? key_of(id) : -1;
    if (percent) *percent = 0;
    if (key < 0) return STORE_Q_NONE;
    if (key == s_doing && !s_streaming) {
        if (percent && lx_appstore_state() == LX_APPSTORE_BUSY) *percent = lx_appstore_percent();
        return STORE_Q_DOING;
    }
    if (queued(key)) return STORE_Q_WAITING;
    return (store_q_t)s_result[key];
}

void store_queue_cancel(void)
{
    s_nqueue = 0;                       /* the one being written finishes */
    redraw();
}

int store_catalogue_status(void)
{
    return s_fetching && !s_cat_early ? STORE_CAT_READING : s_cat_ok ? STORE_CAT_READY : s_fetch_failed ? STORE_CAT_FAILED : STORE_CAT_NONE;
}

int store_fetch_percent(void)
{
    return s_fetching ? lx_appstore_percent() : -1;
}

void store_fetch_now(void)
{
    if (lx_net_state() == LX_NET_CONNECTED && idle()) {
        s_fetch_failed = false;
        fetch();
    }
}

int store_entries(store_entry_t *out, int max)
{
    if (!s_cat_ok) return 0;
    items_refresh();
    int n = 0;
    for (int i = 0; i < s_nitems && n < max; i++) {
        const item_t *it = &s_items[i];
        if (it->cat < 0 && it->data < 0) continue;          /* only on the card */
        store_entry_t *e = &out[n++];
        memset(e, 0, sizeof(*e));
        snprintf(e->id, sizeof(e->id), "%s", it->id);
        snprintf(e->name, sizeof(e->name), "%s", it->name);
        if (it->data >= 0) {
            const lx_appstore_data_t *d = &s_dat[it->data];
            snprintf(e->app, sizeof(e->app), "%s", d->app);
            e->bytes = d->unpacked > d->size ? d->unpacked : d->size;
            e->group = STORE_G_DATA;
            e->have = it->have;
            continue;
        }
        const lx_appstore_app_t *a = &s_cat[it->cat];
        e->bytes = a->size + lx_appstore_codec_bytes(a);
        e->have = it->path[0] != 0;
        e->group = it->community ? STORE_G_COMMUNITY : it->category == CAT_EMU ? STORE_G_EMU :
                   it->category == CAT_GAMES ? STORE_G_GAMES : it->category == CAT_EDU ? STORE_G_EDU :
                   it->category == CAT_PROD ? STORE_G_PROD : STORE_G_TOOLS;
    }
    return n;
}

void store_set_root(const char *volume)
{
    snprintf(s_root_pref, sizeof(s_root_pref), "%s", volume ? volume : "");
}
int store_updates(void)         { return s_updates; }

bool store_take_changed(void)
{
    bool c = s_changed;
    s_changed = false;
    return c;
}

/* A visible Store screen shows the new state */
static void redraw(void)
{
    if (s_confirm) return;
    if (lv_screen_active() == s_dscr) detail_show();
    else if (lv_screen_active() == s_scr) list_show();
}

/* Progress without rebuilding the rows */
static void show_percent(int pct)
{
    char buf[48];
    const char *id = key_id(s_doing);
    if (!id[0]) return;
    snprintf(s_status_text, sizeof(s_status_text), s_streaming ? "Loading %s into PSRAM... %d%%" : "Installing %s... %d%%",
             key_name(s_doing), pct);
    if (lv_screen_active() == s_scr) {
        lv_label_set_text(s_status, s_status_text);
        for (int k = 0; k < s_nrows; k++) {
            if (strcmp(s_row_id[k], id) != 0) continue;
            snprintf(buf, sizeof(buf), "%d%%", pct);
            lv_label_set_text(s_row_state[k], buf);
        }
    } else if (lv_screen_active() == s_dscr && s_dstate && strcmp(s_detail_id, id) == 0) {
        snprintf(buf, sizeof(buf), s_streaming ? "Loading into PSRAM... %d%%" : "Installing... %d%%", pct);
        lv_label_set_text(s_dstate, buf);
    }
}

void store_tick(void)
{
    static int shown = -1;
    static bool tried;
    static int storage_seen = -1;
    int storage_now = app_storage(NULL) ? 1 : 0;
    if (storage_now != storage_seen) {
        storage_seen = storage_now;
        if (lv_screen_active() == s_scr) list_show();
    }
    if (!tried && lx_net_state() == LX_NET_CONNECTED && idle()) {
        tried = true;                   /* once Wi-Fi is up: the update count for the tile */
        fetch();
    }
    lx_appstore_state_t st = lx_appstore_state();
    if (st == LX_APPSTORE_BUSY && s_fetching && !s_cat_early && lx_appstore_listed()) {
        cat_take();                     /* the list now; the data files and icons are still coming */
        s_cat_early = true;
        items_refresh();
        ESP_LOGI(TAG, "catalogue listed: %d apps (icons still coming)", s_ncat);
        redraw();
    }
    if (st == LX_APPSTORE_BUSY) {
        int pct = lx_appstore_percent();
        if (pct == shown) return;
        shown = pct;
        if (s_doing >= 0) {
            show_percent(pct);
        } else if (s_fetching && pct > 0 && lv_screen_active() == s_scr) {
            snprintf(s_status_text, sizeof(s_status_text), "Getting the app icons... %d%%", pct);
            lv_label_set_text(s_status, s_status_text);
        }
        return;
    }
    if (st == LX_APPSTORE_IDLE) return;
    char err[112];
    snprintf(err, sizeof(err), "%s", lx_appstore_error());
    if (s_streaming && s_doing >= 0) {
        const lx_appstore_app_t *a = cat_app(s_doing);
        void *image = NULL;
        size_t image_len = 0;
        bool got_image = st == LX_APPSTORE_DONE && lx_appstore_take_stream(&image, &image_len);
        char path[160] = "";
        if (a) {
            if (a->folder[0])
                snprintf(path, sizeof(path), APPS_DIR "/%s/%s/%s", a->folder, a->dir, a->file);
            else
                snprintf(path, sizeof(path), APPS_DIR "/%s/%s", a->dir, a->file);
        }
        lx_appstore_reset();
        s_streaming = false;
        s_doing = -1;
        shown = -1;
        if (got_image && path[0]) {
            ESP_LOGI(TAG, "launching %s from PSRAM without installing", path);
            home_launch_memory(path, image, image_len);
            return;
        }
        if (image) heap_caps_free(image);
        snprintf(s_status_text, sizeof(s_status_text), LV_SYMBOL_WARNING " %s",
                 err[0] ? err : "Could not launch app from PSRAM");
        redraw();
        ui_message("Could not launch app", err[0] ? err : "The downloaded app could not be launched from PSRAM.");
        return;
    }
    lx_appstore_reset();
    shown = -1;
    if (s_fetching) {
        s_fetching = false;
        if (st == LX_APPSTORE_DONE) {
            if (!s_cat_early) cat_take();
            s_cat_early = false;
            bool pads = lx_appstore_gamepads_updated();
            if (pads) lx_input_pad_reload_maps();
            items_refresh();
            snprintf(s_status_text, sizeof(s_status_text), "%d apps online%s", s_ncat,
                     pads ? ", controller database updated" : "");
        } else {
            snprintf(s_status_text, sizeof(s_status_text), LV_SYMBOL_WARNING " %s", err);
            s_fetch_failed = true;
            items_refresh();
        }
        s_cat_early = false;
        ESP_LOGI(TAG, "catalogue %s: %d apps, %d updates", st == LX_APPSTORE_DONE ? "read" : "failed",
                 s_ncat, s_updates);
        redraw();
        install_next();                 /* what was picked while it ran */
        return;
    }
    if (s_doing < 0) return;
    int key = s_doing;
    s_doing = -1;
    if (st == LX_APPSTORE_DONE) {
        s_changed = true;
        s_fails = 0;
        s_result[key] = STORE_Q_DONE;
        const lx_appstore_app_t *a = key_data(key) ? NULL : cat_app(key);
        snprintf(s_status_text, sizeof(s_status_text), "%s %s installed", key_name(key), a ? a->version : "");
    } else {
        s_result[key] = STORE_Q_FAILED;
        if (++s_fails >= MAX_FAILS) queue_drop_all();   /* the rest would likely fail too */
        snprintf(s_status_text, sizeof(s_status_text), LV_SYMBOL_WARNING " %s", err);
    }
    items_refresh();
    install_next();
    redraw();
}
