/* Starting esp_hosted (the C6) with the board's wiring.
 *
 * esp_hosted used to start itself before app_main (CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN) with the
 * pins and clock of the build's sdkconfig. Now the board says how its C6 is wired (bsp_c6_sdio) and this
 * starts esp_hosted after bsp_init, so boards wired differently can share one image
 * (docs/MULTI_BOARD_PLAN.md). The SD card shares the SDMMC host (slot 0): sdmmc_host_init() answers OK
 * when it is already up, so either may start it first. */
#include "lx_net.h"
#include "bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "lx_hosted";

#if LX_HOSTED_MAJOR >= 3
#include "esp_hosted.h"
#include "esp_hosted_transport_config.h"

/* Only in builds whose C6 is on SDIO (esp_hosted compiles them for that transport): weak, so an SPI board links */
extern struct eh_host_sdio_config eh_host_get_default_sdio_config(void) __attribute__((weak));
extern eh_host_transport_err_t eh_host_sdio_set_config(struct eh_host_sdio_config *config) __attribute__((weak));

static void board_config(void)
{
    const bsp_c6_sdio_t *b = bsp_c6_sdio();
    if (!b) return;
    if (!eh_host_get_default_sdio_config || !eh_host_sdio_set_config) {
        ESP_LOGE(TAG, "the board's C6 is on SDIO, but this build's esp_hosted is not: build settings kept");
        return;
    }
    struct eh_host_sdio_config c = eh_host_get_default_sdio_config();   /* rx mode, block mode, iomux */
    c.slot = b->slot;
    c.bus_width = b->width;
    c.clock_freq_khz = b->clock_khz;
    c.pin_clk.pin = b->clk;
    c.pin_cmd.pin = b->cmd;
    c.pin_d0.pin = b->d0;
    c.pin_d1.pin = b->d1;
    c.pin_d2.pin = b->d2;
    c.pin_d3.pin = b->d3;
    c.pin_reset.pin = b->reset;
    if (b->queue) c.tx_queue_size = c.rx_queue_size = b->queue;
    eh_host_transport_err_t rc = eh_host_sdio_set_config(&c);
    if (rc != EH_HOST_TRANSPORT_RC_OK) {
        ESP_LOGE(TAG, "C6 config refused (%d): build settings kept", (int)rc);
        return;
    }
    ESP_LOGI(TAG, "C6 on SDIO slot %u, %u-bit, %u kHz: clk %d cmd %d d0-d3 %d %d %d %d, reset %d, queues %u",
             c.slot, c.bus_width, (unsigned)c.clock_freq_khz, b->clk, b->cmd, b->d0, b->d1, b->d2, b->d3,
             b->reset, (unsigned)c.tx_queue_size);
}

static void hosted_task(void *arg)
{
    (void)arg;
    /* esp_hosted waits for the C6 to answer here; Wi-Fi calls before it is up wait on esp_hosted's own lock */
    if (esp_hosted_init() != 0 || esp_hosted_connect_to_slave() != 0)
        ESP_LOGE(TAG, "esp_hosted did not start");
    vTaskDelete(NULL);
}

void lx_net_hosted_start(void)
{
    static bool started;
    if (started) return;
    started = true;
    if (bsp_info()->caps & BSP_CAP_NO_WIFI) {
        ESP_LOGI(TAG, "no Wi-Fi companion on this board: esp_hosted not started");
        return;
    }
    board_config();
    /* as esp_hosted's own start did: its own task, so app_main goes on with the display meanwhile */
    if (xTaskCreate(hosted_task, "eh_init", 4096, NULL, 23, NULL) != pdPASS)
        ESP_LOGE(TAG, "no task to start esp_hosted");
}

#else   /* esp_hosted 2.x (retired boards) still starts itself before app_main */
void lx_net_hosted_start(void)
{
    if (bsp_c6_sdio()) ESP_LOGW(TAG, "esp_hosted %d.x: the board's C6 config is not used", LX_HOSTED_MAJOR);
}
#endif
