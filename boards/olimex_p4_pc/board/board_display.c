/*
 * BSP display — HDMI through a Lontium LT8912B MIPI-DSI -> HDMI bridge (2 lanes), 1280x720 at 60 Hz,
 * double-buffered DPI.
 *
 * The bridge takes RGB888 only. The P4's DSI bridge can convert RGB565 framebuffers on the way out
 * (esp_lcd's in_color_format RGB565, out_color_format RGB888), but on this board that gives a blue screen
 * (an underrun, per esp_lcd; tested on chip v1.0, IDF 5.5.6). So the DPI scans out RGB888, as Olimex's
 * demo does, and the BSP contract stays RGB565 the way the Waveshare
 * RPi port keeps it (boards/waveshare_p4_rpi_dsi/board/board_display.c, docs/PORT_WAVESHARE_P4.md): the
 * launcher draws into two RGB565 shadow buffers and bsp_display_show() has the PPA convert one into the
 * hidden RGB888 scan-out buffer of the same index before switching to it.
 *
 * The LT8912B register sequence is Espressif's esp_lcd_lt8912b driver (esp-bsp, Apache-2.0,
 * SPDX-FileCopyrightText: 2023-2024 Espressif Systems (Shanghai) CO LTD), as Olimex's ESP32-P4-PC demo runs
 * it: written here over the board's I2C bus so the DPI panel stays the launcher's own (two framebuffers,
 * flip on vsync, as on every other board). The bridge has no reset or enable line: it is set up from scratch
 * at every start, which also covers software restarts. There is no backlight: brightness does nothing.
 */
#include "board_internal.h"
#include "board_pins.h"

#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "driver/ppa.h"
#include "hal/axi_icm_ll.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "bsp_disp";

#define NUM_FBS 2
#define FB_BYTES   (BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2)
#define SCAN_BYTES (BOARD_LCD_H_RES * BOARD_LCD_V_RES * 3)

static esp_lcd_panel_handle_t s_panel;
static uint8_t *s_scan[NUM_FBS];        /* RGB888, scanned out by the DPI */
static uint16_t *s_fbs[NUM_FBS];        /* RGB565, what the launcher draws into */
static ppa_client_handle_t s_ppa_srm, s_ppa_blend;
static uint8_t *s_fg_a4;                /* blend foreground: A4, all 0 = fully transparent */
static bool s_use_blend;                /* convert with the blend engine (set if it matches SRM) */
static int s_visible;
static volatile bool s_flip_pending, s_scan_off;
static SemaphoreHandle_t s_vsync;
static i2c_master_dev_handle_t s_lt_main, s_lt_cec, s_lt_avi;

/* RGB565 buffer -> RGB888 scan-out buffer, whole frame (as in the Waveshare RPi port). The blend engine is
 * a plain pixel pipe; the SRM engine is built for scaling and works in blocks. Blend reads a foreground too:
 * a transparent A4 one, so the output is the background as is. */
static esp_err_t convert(ppa_client_handle_t engine, const uint16_t *src, uint8_t *dst)
{
    if (engine == s_ppa_blend) {
        ppa_blend_oper_config_t op = {
            .in_bg = {
                .buffer = src,
                .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
                .block_w = BOARD_LCD_H_RES, .block_h = BOARD_LCD_V_RES,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .in_fg = {
                .buffer = s_fg_a4,
                .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
                .block_w = BOARD_LCD_H_RES, .block_h = BOARD_LCD_V_RES,
                .blend_cm = PPA_BLEND_COLOR_MODE_A4,
            },
            .out = {
                .buffer = dst,
                .buffer_size = SCAN_BYTES,
                .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB888,
            },
            .bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
            .bg_alpha_fix_val = 255,
            .fg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
            .fg_alpha_fix_val = 0,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        return ppa_do_blend(engine, &op);
    }
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = src,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
            .block_w = BOARD_LCD_H_RES, .block_h = BOARD_LCD_V_RES,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst,
            .buffer_size = SCAN_BYTES,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(engine, &op);
}

/* Use the blend engine only if it gives the same bytes as SRM: a test pattern through both, compared */
static void pick_engine(void)
{
    uint8_t *ref = heap_caps_aligned_alloc(128, SCAN_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!ref) return;
    uint16_t *src = s_fbs[1];
    for (int i = 0; i < BOARD_LCD_H_RES * BOARD_LCD_V_RES; i++) src[i] = (uint16_t)(i * 40503u >> 7);
    esp_cache_msync(src, FB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    int64_t t0 = esp_timer_get_time();
    esp_err_t e1 = convert(s_ppa_srm, src, ref);
    int64_t t1 = esp_timer_get_time();
    esp_err_t e2 = convert(s_ppa_blend, src, s_scan[1]);
    int64_t t2 = esp_timer_get_time();
    esp_cache_msync(ref, SCAN_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    esp_cache_msync(s_scan[1], SCAN_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    bool same = e1 == ESP_OK && e2 == ESP_OK && memcmp(ref, s_scan[1], SCAN_BYTES) == 0;
    s_use_blend = same;
    ESP_LOGI(TAG, "565->888: SRM %.2f ms, blend %.2f ms (%s) -> %s", (t1 - t0) / 1e3, (t2 - t1) / 1e3,
             e2 != ESP_OK ? esp_err_to_name(e2) : same ? "same bytes" : "DIFFERENT bytes", same ? "blend" : "SRM");
    heap_caps_free(ref);
    memset(src, 0, FB_BYTES);
}

static bool IRAM_ATTR on_refresh_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                                      void *user_ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_vsync, &woken);
    return woken == pdTRUE;
}

/* ── LT8912B over I2C ─────────────────────────────────────────── */

typedef struct { uint8_t reg, val; } lt_reg_t;

static esp_err_t lt_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(dev, b, sizeof(b), 50);
}

static esp_err_t lt_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(dev, &reg, 1, val, 1, 50);
}

static esp_err_t lt_table(i2c_master_dev_handle_t dev, const lt_reg_t *t, size_t n)
{
    for (size_t i = 0; i < n; i++) ESP_RETURN_ON_ERROR(lt_write(dev, t[i].reg, t[i].val), TAG, "LT8912B reg 0x%02x", t[i].reg);
    return ESP_OK;
}
#define LT_TABLE(dev, t) lt_table((dev), (t), sizeof(t) / sizeof((t)[0]))

/* Main (0x48): digital clocks, TX analog, CBUS analog, HDMI PLL analog */
static const lt_reg_t k_main_init[] = {
    { 0x02, 0xf7 }, { 0x08, 0xff }, { 0x09, 0xff }, { 0x0a, 0xff }, { 0x0b, 0x7c }, { 0x0c, 0xff },
    { 0x31, 0xe1 }, { 0x32, 0xe1 }, { 0x33, 0x0c }, { 0x37, 0x00 }, { 0x38, 0x22 }, { 0x60, 0x82 },
    { 0x39, 0x45 }, { 0x3a, 0x00 }, { 0x3b, 0x00 },
    { 0x44, 0x31 }, { 0x55, 0x44 }, { 0x57, 0x01 }, { 0x5a, 0x02 },
    /* MIPI analog: no P/N swap, EQ */
    { 0x3e, 0xd6 }, { 0x3f, 0xd4 }, { 0x41, 0x3c },
};

/* CEC/DSI (0x49): MIPI receiver basics (termination, settle, 2 lanes, no lane swap, h/v shift 3) */
static const lt_reg_t k_mipi_basic[] = {
    { 0x10, 0x01 }, { 0x11, 0x10 }, { 0x13, 0x02 }, { 0x14, 0x00 }, { 0x15, 0x00 }, { 0x1a, 0x03 }, { 0x1b, 0x03 },
};

/* CEC/DSI (0x49): DDS (the bridge's pixel clock recovery) */
static const lt_reg_t k_dds[] = {
    { 0x4e, 0x93 }, { 0x4f, 0x3e }, { 0x50, 0x29 }, { 0x51, 0x80 }, { 0x1e, 0x4f }, { 0x1f, 0x5e }, { 0x20, 0x01 },
    { 0x21, 0x2c }, { 0x22, 0x01 }, { 0x23, 0xfa }, { 0x24, 0x00 }, { 0x25, 0xc8 }, { 0x26, 0x00 }, { 0x27, 0x5e },
    { 0x28, 0x01 }, { 0x29, 0x2c }, { 0x2a, 0x01 }, { 0x2b, 0xfa }, { 0x2c, 0x00 }, { 0x2d, 0xc8 }, { 0x2e, 0x00 },
    { 0x42, 0x64 }, { 0x43, 0x00 }, { 0x44, 0x04 }, { 0x45, 0x00 }, { 0x46, 0x59 }, { 0x47, 0x00 }, { 0x48, 0xf2 },
    { 0x49, 0x06 }, { 0x4a, 0x00 }, { 0x4b, 0x72 }, { 0x4c, 0x45 }, { 0x4d, 0x00 }, { 0x52, 0x08 }, { 0x53, 0x00 },
    { 0x54, 0xb2 }, { 0x55, 0x00 }, { 0x56, 0xe4 }, { 0x57, 0x0d }, { 0x58, 0x00 }, { 0x59, 0xe4 }, { 0x5a, 0x8a },
    { 0x5b, 0x00 }, { 0x5c, 0x34 }, { 0x51, 0x00 },
};

/* AVI (0x4A): I2S audio settings Espressif's driver writes (the board sends no audio over HDMI) */
static const lt_reg_t k_avi_audio[] = {
    { 0x06, 0x08 }, { 0x07, 0xf0 }, { 0x34, 0xd2 }, { 0x0f, 0x2b },
};

/* Main (0x48): LVDS bypass PLL settings (needed by the HDMI path too in Espressif's sequence), core PLL reset */
static const lt_reg_t k_lvds[] = {
    { 0x44, 0x30 }, { 0x51, 0x05 }, { 0x50, 0x24 }, { 0x51, 0x2d }, { 0x52, 0x04 }, { 0x69, 0x0e }, { 0x69, 0x8e },
    { 0x6a, 0x00 }, { 0x6c, 0xb8 }, { 0x6b, 0x51 }, { 0x04, 0xfb }, { 0x04, 0xff }, { 0x7f, 0x00 }, { 0xa8, 0x13 },
};

static esp_err_t lt_video_setup(void)
{
    const uint16_t htotal = BOARD_LCD_H_RES + BOARD_HFP + BOARD_HSW + BOARD_HBP;
    const uint16_t vtotal = BOARD_LCD_V_RES + BOARD_VFP + BOARD_VSW + BOARD_VBP;
    const lt_reg_t t[] = {
        { 0x18, BOARD_HSW & 0xff }, { 0x19, BOARD_VSW & 0xff },
        { 0x1c, BOARD_LCD_H_RES & 0xff }, { 0x1d, BOARD_LCD_H_RES >> 8 },
        { 0x2f, 0x0c },                                         /* FIFO buffer length 12 */
        { 0x34, htotal & 0xff }, { 0x35, htotal >> 8 }, { 0x36, vtotal & 0xff }, { 0x37, vtotal >> 8 },
        { 0x38, BOARD_VBP & 0xff }, { 0x39, BOARD_VBP >> 8 }, { 0x3a, BOARD_VFP & 0xff }, { 0x3b, BOARD_VFP >> 8 },
        { 0x3c, BOARD_HBP & 0xff }, { 0x3d, BOARD_HBP >> 8 }, { 0x3e, BOARD_HFP & 0xff }, { 0x3f, BOARD_HFP >> 8 },
    };
    return LT_TABLE(s_lt_cec, t);
}

/* AVI infoframe: RGB, 16:9, VIC 0 (the 80 MHz mode is no CEA one), and the sync polarity */
static esp_err_t lt_avi_infoframe(void)
{
    const uint8_t pb2 = (0x02 << 4) + 0x08, pb4 = 0;           /* 16:9, same as picture; VIC */
    const uint8_t pb0 = (pb2 + pb4) <= 0x5f ? 0x5f - pb2 - pb4 : 0x15f - pb2 - pb4;    /* checksum */
    ESP_RETURN_ON_ERROR(lt_write(s_lt_avi, 0x3c, 0x41), TAG, "null packets");
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0xab, BOARD_H_POL * 2 + BOARD_V_POL), TAG, "sync polarity");
    const lt_reg_t t[] = { { 0x43, pb0 }, { 0x44, 0x10 }, { 0x45, pb2 }, { 0x46, 0x00 }, { 0x47, pb4 } };
    return LT_TABLE(s_lt_avi, t);
}

static esp_err_t lt_mipi_rx_reset(void)
{
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0x03, 0x7f), TAG, "MIPI RX reset");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0x03, 0xff), TAG, "MIPI RX reset");
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0x05, 0xfb), TAG, "DDS reset");
    vTaskDelay(pdMS_TO_TICKS(10));
    return lt_write(s_lt_main, 0x05, 0xff);
}

static esp_err_t lt8912b_init(void)
{
    i2c_master_bus_handle_t bus = board_i2c_bus();
    ESP_RETURN_ON_FALSE(bus, ESP_ERR_INVALID_STATE, TAG, "no I2C bus");
    i2c_device_config_t dc = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .scl_speed_hz = BOARD_LT8912B_I2C_HZ };
    dc.device_address = BOARD_LT8912B_MAIN;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dc, &s_lt_main), TAG, "LT8912B main");
    dc.device_address = BOARD_LT8912B_CEC;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dc, &s_lt_cec), TAG, "LT8912B CEC/DSI");
    dc.device_address = BOARD_LT8912B_AVI;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dc, &s_lt_avi), TAG, "LT8912B AVI");

    uint8_t id[2] = { 0 };
    if (lt_read(s_lt_main, 0x00, &id[0]) != ESP_OK) {
        ESP_LOGE(TAG, "LT8912B does not answer at 0x%02x", BOARD_LT8912B_MAIN);
        return ESP_ERR_NOT_FOUND;
    }
    lt_read(s_lt_main, 0x01, &id[1]);
    ESP_LOGI(TAG, "LT8912B chip id %02x %02x", id[0], id[1]);       /* logged for bring-up, not checked */

    ESP_RETURN_ON_ERROR(LT_TABLE(s_lt_main, k_main_init), TAG, "main init");
    ESP_RETURN_ON_ERROR(LT_TABLE(s_lt_cec, k_mipi_basic), TAG, "MIPI basic");
    ESP_RETURN_ON_ERROR(LT_TABLE(s_lt_cec, k_dds), TAG, "DDS");
    ESP_RETURN_ON_ERROR(lt_video_setup(), TAG, "video");
    uint8_t hs_l = 0, hs_h = 0, vs_l = 0, vs_h = 0;                 /* what the receiver sees (logged only) */
    lt_read(s_lt_main, 0x9c, &hs_l);
    lt_read(s_lt_main, 0x9d, &hs_h);
    lt_read(s_lt_main, 0x9e, &vs_l);
    lt_read(s_lt_main, 0x9f, &vs_h);
    ESP_LOGI(TAG, "LT8912B MIPI input: hsync %02x%02x, vsync %02x%02x", hs_h, hs_l, vs_h, vs_l);
    ESP_RETURN_ON_ERROR(lt_video_setup(), TAG, "video");
    ESP_RETURN_ON_ERROR(lt_avi_infoframe(), TAG, "AVI infoframe");
    ESP_RETURN_ON_ERROR(lt_mipi_rx_reset(), TAG, "MIPI RX reset");
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0xb2, 0x01), TAG, "HDMI mode");     /* 0 = DVI */
    ESP_RETURN_ON_ERROR(LT_TABLE(s_lt_avi, k_avi_audio), TAG, "audio");
    ESP_RETURN_ON_ERROR(LT_TABLE(s_lt_main, k_lvds), TAG, "LVDS bypass");
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0x44, 0x31), TAG, "LVDS off");
    ESP_RETURN_ON_ERROR(lt_write(s_lt_main, 0x33, 0x0e), TAG, "HDMI on");

    uint8_t hpd = 0;
    lt_read(s_lt_main, 0xc1, &hpd);
    ESP_LOGI(TAG, "LT8912B HDMI out on, %s", (hpd & 0x80) ? "monitor connected" : "no monitor (hot-plug low)");
    return ESP_OK;
}

/* ── BSP ──────────────────────────────────────────────────────── */

esp_err_t bsp_display_init(void)
{
    if (s_panel) return ESP_OK;

    /* MIPI D-PHY power */
    esp_ldo_channel_handle_t ldo = NULL;
    esp_ldo_channel_config_t ldo_cfg = { .chan_id = BOARD_DSI_PHY_LDO_CHAN, .voltage_mv = BOARD_DSI_PHY_LDO_MV };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &ldo), TAG, "DSI PHY LDO");

    esp_lcd_dsi_bus_handle_t bus;
    esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = BOARD_DSI_LANES,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = BOARD_DSI_LANE_MBPS,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &bus), TAG, "DSI bus");

    esp_lcd_dpi_panel_config_t dpi_cfg = {
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_PLL_F160M,      /* 160 / 2 = exactly 80 MHz */
        .dpi_clock_freq_mhz = BOARD_PCLK_MHZ,
        .virtual_channel = 0,
        .in_color_format = LCD_COLOR_FMT_RGB888,            /* no conversion in the DSI bridge: see the top */
        .num_fbs = NUM_FBS,
        .video_timing = {
            .h_size = BOARD_LCD_H_RES,
            .v_size = BOARD_LCD_V_RES,
            .hsync_pulse_width = BOARD_HSW,
            .hsync_back_porch = BOARD_HBP,
            .hsync_front_porch = BOARD_HFP,
            .vsync_pulse_width = BOARD_VSW,
            .vsync_back_porch = BOARD_VBP,
            .vsync_front_porch = BOARD_VFP,
        },
        .flags.disable_lp = true,                           /* as Olimex's HDMI setting */
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_dpi(bus, &dpi_cfg, &s_panel), TAG, "DPI panel");

    /* The buffers and the PPA engine test come first, while the DPI is still stopped: the test's two
     * full-frame conversions can't starve the scan-out then */
    void *fb0 = NULL, *fb1 = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, NUM_FBS, &fb0, &fb1), TAG, "fbs");
    s_scan[0] = fb0;
    s_scan[1] = fb1;
    for (int i = 0; i < NUM_FBS; i++) {
        s_fbs[i] = heap_caps_aligned_calloc(128, 1, FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        ESP_RETURN_ON_FALSE(s_fbs[i], ESP_ERR_NO_MEM, TAG, "RGB565 buffers");
    }
    ppa_client_config_t ppa_cfg = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_cfg, &s_ppa_srm), TAG, "PPA SRM");
    size_t a4_bytes = BOARD_LCD_H_RES * BOARD_LCD_V_RES / 2;
    s_fg_a4 = heap_caps_aligned_calloc(128, 1, a4_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    ppa_cfg.oper_type = PPA_OPERATION_BLEND;
    if (s_fg_a4 && ppa_register_client(&ppa_cfg, &s_ppa_blend) == ESP_OK) {
        esp_cache_msync(s_fg_a4, a4_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        pick_engine();
    }

    for (int i = 0; i < NUM_FBS; i++) {
        memset(s_scan[i], 0, SCAN_BYTES);
        esp_cache_msync(s_scan[i], SCAN_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        esp_cache_msync(s_fbs[i], FB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    /* RGB888 at 80 MHz is 240 MB/s of PSRAM reads that must never stall (an underrun breaks the DSI
     * stream: blue screen), while each 565->888 pass moves ~200 MB/s through the PPA's
     * DMA2D. The DPI's scan-out runs on the DW-GDMA: its reads get the top AXI priority (default 0 for all). */
    axi_icm_ll_set_dw_gdma_qos_arbiter_prio(0, 0, 15);
    axi_icm_ll_set_dw_gdma_qos_arbiter_prio(1, 0, 15);

    /* The bridge is set up before the video starts, as Espressif's driver does */
    esp_err_t err = lt8912b_init();
    if (err != ESP_OK) ESP_LOGE(TAG, "LT8912B setup failed (%s): no HDMI picture", esp_err_to_name(err));

    s_vsync = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_vsync, ESP_ERR_NO_MEM, TAG, "vsync");
    esp_lcd_dpi_panel_event_callbacks_t cbs = { .on_refresh_done = on_refresh_done };
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_panel, &cbs, NULL), TAG, "callbacks");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "DPI start");
    bsp_display_show(0);

    /* The launcher runs headless when this fails; DevLink still works. The DPI scan-out runs either way, so
     * a bridge that answers later (it has no reset line) only needs a restart. */
    board_set_cap(BSP_CAP_DISPLAY);

    ESP_LOGI(TAG, "HDMI %dx%d@60 (LT8912B), RGB888 scan-out %p %p, RGB565 %p %p", BOARD_LCD_H_RES, BOARD_LCD_V_RES,
             s_scan[0], s_scan[1], s_fbs[0], s_fbs[1]);
    return ESP_OK;
}

int bsp_display_fb_count(void)
{
    return s_panel ? NUM_FBS : 0;
}

uint16_t *bsp_display_fb(int index)
{
    return (s_panel && index >= 0 && index < NUM_FBS) ? s_fbs[index] : NULL;
}

esp_err_t bsp_display_show(int index)
{
    if (!s_panel || index < 0 || index >= NUM_FBS) return ESP_ERR_INVALID_ARG;
    esp_cache_msync(s_fbs[index], FB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    /* Scan-out buffer `index` is hidden: callers wait for the last flip before drawing into
     * buffer `index`, so the DPI is on the other one */
    esp_err_t err = convert(s_use_blend ? s_ppa_blend : s_ppa_srm, s_fbs[index], s_scan[index]);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PPA 565->888 failed: %s", esp_err_to_name(err));
        return err;
    }
    /* One of the driver's own framebuffers: it switches scan-out to it instead of copying */
    err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, s_scan[index]);
    if (err == ESP_OK) {
        s_visible = index;
        xSemaphoreTake(s_vsync, 0);
        s_flip_pending = true;
    }
    return err;
}

bool bsp_display_wait_flip(uint32_t timeout_ms)
{
    if (s_scan_off) s_flip_pending = false;     /* nothing is scanned out */
    if (!s_flip_pending) return true;
    bool ok = xSemaphoreTake(s_vsync, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
    if (ok) s_flip_pending = false;
    return ok;
}

int bsp_display_visible(void)
{
    return s_visible;
}

bool bsp_display_wait_vsync(uint32_t timeout_ms)
{
    if (!s_vsync) return false;
    if (s_scan_off) {
        vTaskDelay(pdMS_TO_TICKS(16));
        return true;
    }
    xSemaphoreTake(s_vsync, 0);     /* drop a stale edge */
    return xSemaphoreTake(s_vsync, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

/* A monitor has its own brightness: nothing to do (the launcher's idle dimming has no effect on HDMI) */
void bsp_display_backlight(int percent)
{
    (void)percent;
}

/* The DSI host's pattern generator takes over and the frame DMA stops reading PSRAM; turning it
 * back on resumes the frame buffers. */
esp_err_t bsp_display_scanout(bool on)
{
    if (!s_panel) return ESP_ERR_INVALID_STATE;
    if (on != s_scan_off) return ESP_OK;
    if (!on) {
        s_scan_off = true;
        return esp_lcd_dpi_panel_set_pattern(s_panel, MIPI_DSI_PATTERN_BAR_HORIZONTAL);
    }
    esp_err_t e = esp_lcd_dpi_panel_set_pattern(s_panel, MIPI_DSI_PATTERN_NONE);
    s_scan_off = false;
    xSemaphoreTake(s_vsync, 0);
    return e;
}
