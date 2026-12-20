/*
 * Board Support Package contract.
 *
 * The launcher core only ever talks to the hardware through this header. Each
 * board implements it in boards/<board_id>/board/ (component name "board"),
 * selected at configure time with -DLX_BOARD=<board_id>.
 * See docs/ARCHITECTURE.md §7.1. Grows phase by phase (display, touch, audio, buttons).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Board capability flags */
#define BSP_CAP_SDCARD    (1u << 0)
#define BSP_CAP_DISPLAY   (1u << 1)
#define BSP_CAP_TOUCH     (1u << 2)
#define BSP_CAP_AUDIO     (1u << 3)
#define BSP_CAP_GPIO_PAD  (1u << 4)
#define BSP_CAP_PADDLE    (1u << 5)
#define BSP_CAP_USB_HOST  (1u << 6)
#define BSP_CAP_BATTERY   (1u << 7)
#define BSP_CAP_RTC       (1u << 8)
#define BSP_CAP_KEYBOARD  (1u << 9)   /* a keyboard of the board's own may come and go: poll bsp_keyboard_read */
#define BSP_CAP_CHARGE    (1u << 10)  /* the board can turn its battery's charging on and off: bsp_set_charge */
#define BSP_CAP_CAMERA    (1u << 11)  /* a camera may be fitted: bsp_camera_init tells whether it answers */
#define BSP_CAP_MIC       (1u << 12)  /* a microphone: bsp_audio_in_* */
#define BSP_CAP_BATTERY_ASK (1u << 13) /* bsp_battery_mv can't tell an empty connector from a full cell: the
                                         launcher shows the battery only when Settings says one is fitted */
#define BSP_CAP_C6_NO_BT  (1u << 14)  /* don't use the C6 for Bluetooth (its firmware has none, or it was never tested
                                         with it): Bluetooth only on a USB dongle */
#define BSP_CAP_NO_WIFI   (1u << 15)  /* no Wi-Fi companion at all (Olimex ESP32-P4-PC): esp_hosted is never started,
                                         the network is wired Ethernet only (bsp_ethernet_*); Wi-Fi, ESP-NOW and the
                                         C6 firmware are hidden, and Bluetooth needs a USB dongle (set C6_NO_BT too) */

typedef struct {
    const char *id;            /* "guition_p4_43"                       */
    const char *name;          /* human readable                        */
    uint32_t    caps;          /* BSP_CAP_*                             */
    uint16_t    display_w;     /* panel size in its native orientation  */
    uint16_t    display_h;
    uint16_t    display_rot;   /* how landscape content maps onto the panel:
                                  0 = as is, 90 / 270 = panel is portrait; a landscape
                                  pixel (x, y) lands at panel (y, W-1-x) for 90 and
                                  (H-1-y, x) for 270, W x H = landscape size;
                                  180 = landscape panel mounted upside down: (W-1-x, H-1-y) */
} bsp_info_t;

/* Early board init (power rails, shared buses). Call once at boot. */
esp_err_t bsp_init(void);

const bsp_info_t *bsp_info(void);

/* Mount the SD card FAT filesystem at mount_point (e.g. "/sd"). */
esp_err_t bsp_sdcard_mount(const char *mount_point);
bool      bsp_sdcard_mounted(void);
/* Unmount the card (open files must be closed first) and turn its power off, so it can be taken out;
 * bsp_sdcard_mount mounts it again. The SDMMC host stays up (the C6 may share it). */
esp_err_t bsp_sdcard_unmount(void);

/* ── Display ───────────────────────────────────────────────────────────────
 * The panel scans out one of bsp_display_fb_count() RGB565 framebuffers
 * (display_w x display_h, native orientation, DMA-capable PSRAM).
 * Draw into a hidden one, then bsp_display_show() it: the switch happens at
 * the next refresh, so there is no tearing. */
esp_err_t bsp_display_init(void);
int       bsp_display_fb_count(void);
uint16_t *bsp_display_fb(int index);
esp_err_t bsp_display_show(int index);          /* writes back cache, flips    */
int       bsp_display_visible(void);            /* index currently on screen  */
bool      bsp_display_wait_vsync(uint32_t timeout_ms);
/* Wait until the buffer that was on screen before the last show() is no
 * longer scanned out (returns at once if it already is). Call before drawing
 * into the hidden buffer. */
bool      bsp_display_wait_flip(uint32_t timeout_ms);
void      bsp_display_backlight(int percent);   /* 0 = off                    */
/* Test aid (DevLink "display off"): false stops the panel's scan-out of the frame buffers, so no
 * PSRAM bandwidth goes to the refresh, and turns the backlight off; true restores both. While it is
 * off, wait_flip / wait_vsync return at once / after a frame time. Optional: ESP_ERR_NOT_SUPPORTED
 * on boards that don't have it. */
esp_err_t bsp_display_scanout(bool on);

/* ── Touch ─────────────────────────────────────────────────────────────────
 * Points are reported in landscape coordinates (the same frame lx_canvas and
 * the compositor draw in: display_rot already applied), 0..W-1 x 0..H-1. */
#define BSP_TOUCH_MAX_POINTS 5

typedef struct {
    uint16_t x, y;
    uint16_t size;              /* contact size, 0 if unknown */
    uint8_t  id;                /* track id, stable while the finger is down */
} bsp_touch_point_t;

esp_err_t bsp_touch_init(void);
int       bsp_touch_read(bsp_touch_point_t *pts, int max);   /* -> points down, <0 on error */
/* What the touch controller says about itself, for Settings and DevLink info, e.g. "GT911 800x480, config v99"
 * (the resolution in its own configuration: it tells panel batches apart). False when there is none. */
bool      bsp_touch_describe(char *buf, size_t len);

/* ── Audio ─────────────────────────────────────────────────────────────────
 * The codec runs at one fixed rate (bsp_audio_rate()), 16-bit stereo, set up
 * once at boot. The launcher's mixer resamples app streams to it (§7.4). */
esp_err_t bsp_audio_init(void);
int       bsp_audio_rate(void);
/* Blocks until all frames are queued to the I2S DMA or timeout_ms passes;
 * returns frames written. */
size_t    bsp_audio_write(const int16_t *stereo, size_t frames, uint32_t timeout_ms);
void      bsp_audio_volume(int percent);          /* 0 = mute                    */
/* Microphone (BSP_CAP_MIC): mono 16-bit at bsp_audio_in_rate(), only between start and stop.
 * read blocks until frames are in or timeout_ms passes; returns frames read. The launcher
 * has weak defaults (no microphone) for boards without one. */
esp_err_t bsp_audio_in_start(void);
void      bsp_audio_in_stop(void);
int       bsp_audio_in_rate(void);                 /* 0 when the board has no microphone */
size_t    bsp_audio_in_read(int16_t *mono, size_t frames, uint32_t timeout_ms);
void      bsp_audio_in_gain(int db);              /* input gain, hardware or PCM, 0..42 dB */

/* ── Buttons and analog inputs ─────────────────────────────────────────────
 * Buttons on the board (or an add-on found at init), decoded into the
 * standard gamepad layout: the same bits as PAPP_BTN_* in papp_abi.h.
 * bsp_buttons_init sets BSP_CAP_GPIO_PAD / BSP_CAP_PADDLE for what it finds
 * and returns ESP_ERR_NOT_FOUND if there is nothing. Reads are cheap enough
 * to poll every few ms from a task (not from an ISR). */
#define BSP_BTN_A        (1u << 0)
#define BSP_BTN_B        (1u << 1)
#define BSP_BTN_X        (1u << 2)
#define BSP_BTN_Y        (1u << 3)
#define BSP_BTN_L1       (1u << 4)
#define BSP_BTN_R1       (1u << 5)
#define BSP_BTN_L2       (1u << 6)
#define BSP_BTN_R2       (1u << 7)
#define BSP_BTN_SELECT   (1u << 8)
#define BSP_BTN_START    (1u << 9)
#define BSP_BTN_HOME     (1u << 12)
#define BSP_BTN_UP       (1u << 16)
#define BSP_BTN_DOWN     (1u << 17)
#define BSP_BTN_LEFT     (1u << 18)
#define BSP_BTN_RIGHT    (1u << 19)

#define BSP_ANALOG_PADDLE 0
/* An accelerometer, where the board has one: 32768 is 0 g, 4096 to the g, the board's own axes. Unlike the
 * paddle these are read when asked for (bsp_analog_read may take a bus transaction), not polled. */
#define BSP_ANALOG_ACCEL_X 16
#define BSP_ANALOG_ACCEL_Y 17
#define BSP_ANALOG_ACCEL_Z 18

/* Optional board Ethernet interface. IP/address fields use lwIP network byte order. */
typedef struct {
    char ip[16];
    uint32_t address, netmask, gateway, dns;
} bsp_ethernet_info_t;
esp_err_t bsp_ethernet_init(void);                     /* ESP_ERR_NOT_SUPPORTED when absent */
bool      bsp_ethernet_info(bsp_ethernet_info_t *out); /* true when link has a DHCP address */

esp_err_t bsp_buttons_init(void);
uint32_t  bsp_buttons_read(void);                 /* BSP_BTN_* currently down     */
int       bsp_analog_read(int ch);                /* 0..65535 (calibrated), -1 if absent */

/* A keyboard of the board's own (BSP_CAP_KEYBOARD): keyboard reports as a USB boot
 * keyboard sends them (the modifier byte, up to six HID usages held), oldest first. Returns 1 with the next
 * report, 0 when none is waiting; *present says whether the keyboard is there. Polled from the input task every
 * few ms, which is also when the board looks for it and reads its keys. Boards without one need not define it. */
int       bsp_keyboard_read(bool *present, uint8_t *mods, uint8_t keys[6]);

/* ── Real-time clock ───────────────────────────────────────────────────────
 * Keeps UTC (seconds since 1970) across power-off. bsp_rtc_init sets BSP_CAP_RTC
 * when a clock answers; get returns ESP_ERR_INVALID_STATE when it lost the time
 * (battery out) or was never set. Boards without one return ESP_ERR_NOT_SUPPORTED. */
esp_err_t bsp_rtc_init(void);
esp_err_t bsp_rtc_get(int64_t *utc);
esp_err_t bsp_rtc_set(int64_t utc);

/* Battery voltage in mV at its divider, -1 if the board can't measure it. Without a
 * cell fitted the value is meaningless: callers check it is in the range of a Li-ion. */
int       bsp_battery_mv(void);

/* ── Battery and charging (boards with BSP_CAP_BATTERY / BSP_CAP_CHARGE) ──────
 * A reading of the battery: the whole pack, a cell, the current (positive = charging), and what the charger
 * says. bsp_set_charge allows or stops charging. Boards without them need not define either (the launcher
 * has weak versions that answer ESP_ERR_NOT_SUPPORTED). */
typedef struct {
    int  pack_mv, cell_mv, ma;
    bool charging;            /* the charger says it is charging                 */
    bool charge_enabled;      /* charging is allowed (bsp_set_charge)            */
} bsp_power_t;
esp_err_t bsp_power_read(bsp_power_t *out);
esp_err_t bsp_set_charge(bool on);
/* Switch the board off, if it can do that itself (Tab5: the power chip's off pulse). Returns only when it
 * could not: ESP_ERR_NOT_SUPPORTED (the launcher's weak version) or it is still powered (from USB). */
esp_err_t bsp_power_off(void);

/* ── Camera (boards with BSP_CAP_CAMERA) ─────────────────────────────────────
 * A MIPI-CSI sensor through the ISP. bsp_camera_init sets it up the first time (slow: probes the sensor,
 * starts esp_video) and is cheap after that; ESP_ERR_NOT_FOUND = no sensor answers, ESP_ERR_NOT_SUPPORTED =
 * the board has no camera (the launcher's weak versions). start / stop a stream: frames in PSRAM, DMA-capable.
 * get hands out the newest frame (one at a time: put it back); a sink sees every frame, in the camera's
 * task, before that. BSP_CAM_YUV420 = packed 4:2:0 lines "U Y Y" / "V Y Y", as the PPA and the H.264 engine
 * take it. Boards with a camera implement these with drivers/lx_camdrv. */
#define BSP_CAM_YUV420 0
#define BSP_CAM_RGB565 1
typedef struct {
    char     sensor[24];
    uint16_t w, h;            /* what the ISP gives */
    uint8_t  fps;
} bsp_camera_info_t;
typedef struct {
    const uint8_t *data;
    size_t   len;
    uint16_t w, h;
    uint8_t  fmt;             /* BSP_CAM_* */
    uint32_t seq;             /* frame number since start */
    int64_t  time_us;         /* esp_timer time it was taken */
    int      index;
} bsp_camera_frame_t;
typedef void (*bsp_camera_sink_t)(const bsp_camera_frame_t *f, void *user);
esp_err_t bsp_camera_init(bsp_camera_info_t *info);
esp_err_t bsp_camera_start(int fmt, int buffers);
esp_err_t bsp_camera_stop(void);
esp_err_t bsp_camera_get(bsp_camera_frame_t *f, uint32_t timeout_ms);
void      bsp_camera_put(const bsp_camera_frame_t *f);
/* sink NULL = none; returns once a sink call in progress has finished */
void      bsp_camera_set_sink(bsp_camera_sink_t sink, void *user);
void      bsp_camera_stats(uint32_t *frames, uint32_t *dropped);
/* The chip's H.264 encoder for camera frames (BSP_CAM_YUV420), one stream at a time. enc_frame encodes one
 * frame (blocking, a few ms): *out = Annex-B NAL units (start codes; SPS + PPS before each IDR) in the
 * encoder's buffer, valid until the next call; *key = an IDR frame. ESP_ERR_NOT_SUPPORTED = no encoder. */
esp_err_t bsp_camera_enc_open(int w, int h, int fps, uint32_t bitrate, int gop);
esp_err_t bsp_camera_enc_frame(const void *yuv, size_t len, const uint8_t **out, size_t *out_len, bool *key);
void      bsp_camera_enc_close(void);
/* Picture controls: the ids and units are PAPP_CAM_CTRL_* (papp_abi.h CAM v2), kept equal here. Set while the
 * stream runs or before it; every bsp_camera_start begins from the defaults. ESP_ERR_NOT_SUPPORTED = the board
 * lacks it, ESP_ERR_INVALID_ARG = a value out of range. get: the current value (exposure / gain: what the sensor
 * runs with, also in auto) and its range; the exposure / gain ranges are known once a frame has been taken. */
#define BSP_CAM_CTRL_AUTO_EXPOSURE 1
#define BSP_CAM_CTRL_EXPOSURE      2
#define BSP_CAM_CTRL_GAIN          3
#define BSP_CAM_CTRL_EV            4
#define BSP_CAM_CTRL_AUTO_WB       5
#define BSP_CAM_CTRL_WARMTH        6
#define BSP_CAM_CTRL_BRIGHTNESS    7
#define BSP_CAM_CTRL_CONTRAST      8
#define BSP_CAM_CTRL_SATURATION    9
#define BSP_CAM_CTRL_HUE           10
#define BSP_CAM_CTRL_SHARPNESS     11
#define BSP_CAM_CTRL_COUNT         12
esp_err_t bsp_camera_control_set(int id, int32_t value);
esp_err_t bsp_camera_control_get(int id, int32_t *value, int32_t *min, int32_t *max, int32_t *def);

/* ── Pins for apps (the IRQ interface) ───────────────────────────────────────
 * Bit n set = GPIO n is on a header or port and the board does not use it, so an app may drive it and take
 * its interrupts. Asked at each app start (a board may leave out pins an add-on it found uses). Boards that
 * don't define it give apps no pins (weak version in the launcher answers 0). */
uint64_t bsp_app_gpio_mask(void);

/* ── ESP32-C6 on SDIO (esp_hosted) ───────────────────────────────────────────
 * How the board wires its C6, handed to esp_hosted before it starts (lx_net_hosted_start, right after
 * bsp_init), so one image can serve boards wired differently (docs/MULTI_BOARD_PLAN.md). NULL = the
 * build's own esp_hosted settings (boards with the C6 on SPI, or none). */
typedef struct {
    uint8_t  slot;              /* SDMMC slot (1: slot 0 is the SD card)        */
    uint8_t  width;             /* data lines: 1 or 4                           */
    int8_t   clk, cmd, d0, d1, d2, d3;
    int8_t   reset;             /* the C6's EN line                             */
    uint16_t clock_khz;
    uint16_t queue;             /* TX and RX queue size; 0 = the build's        */
} bsp_c6_sdio_t;
const bsp_c6_sdio_t *bsp_c6_sdio(void);

/* ── Power limits the board needs (were sdkconfig.board options) ─────────────
 * Wi-Fi transmit power cap in 0.25 dBm units after every radio start; 0 = the radio's default (the Tab5's
 * supply dips at full power: brownout / watchdog resets while joining). */
int bsp_wifi_max_tx_qdbm(void);
/* Brownout detector level 0..7 set right after bsp_init (higher = trips at a higher voltage); -1 = keep
 * the build's CONFIG_ESP_BROWNOUT_DET_LVL. */
int bsp_brownout_level(void);

#ifdef __cplusplus
}
#endif
