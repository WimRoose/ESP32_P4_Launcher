/*
 * BSP implementation — Olimex ESP32-P4-PC (HDMI 1280x720, Ethernet, no Wi-Fi, no touch).
 * Board info, the shared I2C bus, the USB hub reset and the SD card here; display, audio and Ethernet in
 * their own files. Capability bits are set as each device comes up.
 *
 * No Wi-Fi companion (BSP_CAP_NO_WIFI): the launcher never starts esp_hosted and the network is the
 * Ethernet port; Bluetooth only on a USB dongle (BSP_CAP_C6_NO_BT). No touch: a USB mouse, keyboard or
 * gamepad drives the home screen. docs/PORT_OLIMEX_P4_PC.md
 */
#include <stdio.h>
#include "board_internal.h"
#include "esp_bit_defs.h"
#include "board_pins.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp";

static bsp_info_t s_info = {
    .id        = "olimex_p4_pc",
    .name      = "Olimex ESP32-P4-PC (HDMI 1280x720)",
    /* USB host through the on-board hub; no Wi-Fi chip; the rest is set at init */
    .caps      = BSP_CAP_USB_HOST | BSP_CAP_NO_WIFI | BSP_CAP_C6_NO_BT,
    .display_w = BOARD_LCD_H_RES,
    .display_h = BOARD_LCD_V_RES,
    .display_rot = 0,                   /* the monitor is landscape */
};

static bool s_sd_mounted;
static sdmmc_card_t *s_sd_card;          /* for bsp_sdcard_unmount */
static sd_pwr_ctrl_handle_t s_sd_pwr;
static char s_sd_mp[16];
static i2c_master_bus_handle_t s_i2c;

/* The FE1.1s hub behind the USB-A sockets: a reset pulse at every start, so a software restart (an update, a
 * crash record) finds it as a power-on does. Olimex's USB test: 20 ms low, then it needs ~200 ms, which the
 * display and SD start-up take before the USB host starts. */
static void usb_hub_reset(void)
{
    gpio_config_t g = { .pin_bit_mask = 1ULL << BOARD_USB_HUB_RST, .mode = GPIO_MODE_OUTPUT };
    if (gpio_config(&g) != ESP_OK) return;
    gpio_set_level(BOARD_USB_HUB_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_USB_HUB_RST, 1);
}

esp_err_t bsp_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = BOARD_I2C_PORT,
        .sda_io_num = BOARD_I2C_SDA,
        .scl_io_num = BOARD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        /* No glitch filter, as Olimex's demo: with 7 (other boards' value) transfers on this bus (2.2K pull-ups,
         * level shifters to every device) were still acknowledged but bytes came out wrong, both ways. The LT8912B
         * then held wrong DDS / MIPI receiver settings, its pixel clock never locked and HDMI had no signal. */
        .glitch_ignore_cnt = 0,
        .flags.enable_internal_pullup = 1,      /* the board has 2.2K ones too */
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_i2c);
    if (err != ESP_OK) ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
    usb_hub_reset();
    return ESP_OK;      /* display / audio report their own absence */
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_i2c;
}

void board_set_cap(uint32_t cap)
{
    s_info.caps |= cap;
}

const bsp_info_t *bsp_info(void)
{
    return &s_info;
}

/* The card's 3.3 V switch (GPIO 45, P-FET, active low) */
static void sd_power(bool on)
{
    static bool configured;
    if (!configured) {
        gpio_config_t g = { .pin_bit_mask = 1ULL << BOARD_SD_PWR, .mode = GPIO_MODE_OUTPUT };
        configured = gpio_config(&g) == ESP_OK;
    }
    gpio_set_level(BOARD_SD_PWR, on ? 0 : 1);
}

esp_err_t bsp_sdcard_mount(const char *mount_point)
{
    if (s_sd_mounted) return ESP_OK;

    /* LDO 4: the SD I/O bank and the pull-ups */
    sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = BOARD_SD_LDO_CHAN };
    sd_pwr_ctrl_handle_t pwr = NULL;
    esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &pwr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD LDO init failed: %s", esp_err_to_name(err));
        return err;
    }
    sd_power(true);
    vTaskDelay(pdMS_TO_TICKS(20));

    for (int attempt = 1; attempt <= 3; attempt++) {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.slot = SDMMC_HOST_SLOT_0;
        host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
        host.pwr_ctrl_handle = pwr;

        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot.width = 4;
        slot.clk = BOARD_SD_CLK;
        slot.cmd = BOARD_SD_CMD;
        slot.d0  = BOARD_SD_D0;
        slot.d1  = BOARD_SD_D1;
        slot.d2  = BOARD_SD_D2;
        slot.d3  = BOARD_SD_D3;
        slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
            .format_if_mount_failed = false,
            .max_files = 16,
            .allocation_unit_size = 16 * 1024,
        };

        sdmmc_card_t *card = NULL;
        err = esp_vfs_fat_sdmmc_mount(mount_point, &host, &slot, &mount_cfg, &card);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "SD mounted at %s (%s, %llu MB)", mount_point, card->cid.name,
                     ((uint64_t)card->csd.capacity * card->csd.sector_size) >> 20);
            s_sd_mounted = true;
            s_sd_card = card;
            s_sd_pwr = pwr;
            snprintf(s_sd_mp, sizeof(s_sd_mp), "%s", mount_point);
            board_set_cap(BSP_CAP_SDCARD);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "SD mount attempt %d failed: %s", attempt, esp_err_to_name(err));

        /* Power-cycle the card (its supply switch and the I/O LDO) before retrying */
        sd_power(false);
        sd_pwr_ctrl_del_on_chip_ldo(pwr);
        pwr = NULL;
        if (attempt == 3) break;
        vTaskDelay(pdMS_TO_TICKS(500));
        if (sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &pwr) != ESP_OK) break;
        sd_power(true);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (pwr) sd_pwr_ctrl_del_on_chip_ldo(pwr);     /* free for a later try */
    sd_power(true);                                 /* as the board starts: a card put in later gets power */
    return err;
}

bool bsp_sdcard_mounted(void)
{
    return s_sd_mounted;
}

/* The SDMMC host stays up (bsp.h): only the card goes */
static esp_err_t sd_host_keep(void) { return ESP_OK; }

esp_err_t bsp_sdcard_unmount(void)
{
    if (!s_sd_mounted) return ESP_OK;
    s_sd_card->host.flags &= ~SDMMC_HOST_FLAG_DEINIT_ARG;
    s_sd_card->host.deinit = sd_host_keep;
    esp_err_t err = esp_vfs_fat_sdcard_unmount(s_sd_mp, s_sd_card);
    if (err != ESP_OK) ESP_LOGW(TAG, "SD unmount: %s", esp_err_to_name(err));
    s_sd_card = NULL;
    s_sd_mounted = false;
    sd_power(false);                                        /* card power off; the next mount turns it on */
    if (s_sd_pwr) sd_pwr_ctrl_del_on_chip_ldo(s_sd_pwr);
    s_sd_pwr = NULL;
    ESP_LOGI(TAG, "SD unmounted");
    return err;
}

/* Pins for apps (IRQ interface): the UEXT connector's SPI and I2C pins, which the board itself doesn't use
 * (4 SCK, 5 CS, 22 SDA, 23 SCL, 53 MOSI, 54 MISO). UEXT's UART pins (37/38) are UART0, the console. The
 * 20-pin EXT1 header is not fitted on the boards as sold. */
uint64_t bsp_app_gpio_mask(void)
{
    return BIT64(4) | BIT64(5) | BIT64(22) | BIT64(23) | BIT64(53) | BIT64(54);
}
