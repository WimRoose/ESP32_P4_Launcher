/*
 * No real-time clock chip on this board (the 32 kHz crystal only serves the P4's own RTC, which loses the
 * time when switched off): the time comes from NTP over the Ethernet or DevLink after each power-on.
 */
#include "board_internal.h"

esp_err_t bsp_rtc_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t bsp_rtc_get(int64_t *utc)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t bsp_rtc_set(int64_t utc)
{
    return ESP_ERR_NOT_SUPPORTED;
}
