/* Olimex ESP32-P4-PC: bsp_ethernet_* = the on-board IP101GRR (components/eth_ip101), the board's only network */
#include "board_pins.h"
#include "eth_ip101.h"

esp_err_t bsp_ethernet_init(void)
{
    static const eth_ip101_pins_t pins = { .mdc = BOARD_ETH_MDC, .mdio = BOARD_ETH_MDIO, .reset = BOARD_ETH_RESET,
                                           .clock = BOARD_ETH_CLOCK, .phy_addr = BOARD_ETH_PHY_ADDR };
    return eth_ip101_start(&pins);
}

bool bsp_ethernet_info(bsp_ethernet_info_t *out) { return eth_ip101_info(out); }
