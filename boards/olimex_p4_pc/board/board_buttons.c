/*
 * No buttons the launcher can use: BOOT (GPIO 35) is also the Ethernet's RMII TXD1, so it can't be read
 * while the network runs. Input is USB (mouse, keyboard, gamepads). The battery divider (GPIO 20, VBAT/2)
 * is behind solder jumpers that are open as the board is sold: no battery reading.
 */
#include "board_internal.h"

esp_err_t bsp_buttons_init(void)
{
    return ESP_ERR_NOT_FOUND;
}

uint32_t bsp_buttons_read(void)
{
    return 0;
}

int bsp_analog_read(int ch)
{
    return -1;
}

int bsp_battery_mv(void)
{
    return -1;
}
