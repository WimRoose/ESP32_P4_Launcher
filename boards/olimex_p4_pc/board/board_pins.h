/* Olimex ESP32-P4-PC pin map (revisions B, C and D: the P4's pins are the same in all three).
 * From Olimex's KiCad schematic (HARDWARE/ESP32-P4-PC-Rev.D), checked against its ESP-IDF demo
 * (SOFTWARE/ESP-IDF/p4_board_demo: sdkconfig.defaults, its function_ev_board BSP copy) and Zephyr's
 * boards/olimex/esp32p4_pc. Careful with that BSP copy: its amplifier (53), backlight (23) and USB (19/20)
 * pins are the EV board's, not this board's. docs/PORT_OLIMEX_P4_PC.md has the details. */
#pragma once

/* HDMI: LT8912B MIPI-DSI -> HDMI bridge on 2 lanes. No reset, enable or interrupt line to the P4 (RC reset,
 * always powered); hot-plug is its register 0xC1 bit 7. The DSI lanes also go to the FPC connector:
 * HDMI or a DSI panel, not both. */
#define BOARD_LCD_H_RES     1280
#define BOARD_LCD_V_RES     720
#define BOARD_DSI_PHY_LDO_CHAN 3
#define BOARD_DSI_PHY_LDO_MV   2500
#define BOARD_DSI_LANES     2
#define BOARD_DSI_LANE_MBPS 1500        /* Olimex's HDMI setting; 80 MHz x 24 bit needs 960 per lane */
#define BOARD_LT8912B_MAIN  0x48
#define BOARD_LT8912B_CEC   0x49        /* CEC / DSI receiver registers */
#define BOARD_LT8912B_AVI   0x4A        /* AVI infoframe, audio */
#define BOARD_LT8912B_I2C_HZ 400000

/* 1280x720 at 60 Hz as Olimex's LT8912B driver sets it (ESP_LCD_LT8912B_VIDEO_TIMING_1280x720_60Hz): not
 * CEA-861's 74.25 MHz mode but an 80 MHz one with a long front porch (the 160 MHz PLL divides to it exactly):
 * 80 MHz / (1800 x 741) = 59.98 Hz. Sync polarity: h positive, v negative. VIC 0, 16:9. */
#define BOARD_PCLK_MHZ      80
#define BOARD_HFP           408
#define BOARD_HSW           32
#define BOARD_HBP           80
#define BOARD_VFP           3
#define BOARD_VSW           5
#define BOARD_VBP           13
#define BOARD_H_POL         1
#define BOARD_V_POL         0

/* One I2C bus for everything: ES8311 (0x18), LT8912B (0x48-0x4A), HDMI DDC (EDID at 0x50), DSI and CSI
 * connectors; 2.2K pull-ups, level shifters to each device */
#define BOARD_I2C_PORT      1
#define BOARD_I2C_SDA       7
#define BOARD_I2C_SCL       8

/* ES8311 straight to the 3.5 mm jack (headphones, CTIA headset microphone on MIC1P): no amplifier, no
 * speaker. Its own 3.3 V LDO is enabled by GPIO 6, pulled up on the board (on by default; left alone). */
#define BOARD_I2S_MCLK      13
#define BOARD_I2S_BCLK      12
#define BOARD_I2S_WS        10
#define BOARD_I2S_DOUT      9           /* P4 -> codec DSDIN (Olimex's sdkconfig.defaults has 9/11 swapped, unused) */
#define BOARD_I2S_DIN       11          /* codec ASDOUT -> P4 */
#define BOARD_AUDIO_RATE    48000
#define BOARD_MIC_GAIN_DB   30

/* microSD on SDMMC slot 0, 4-bit, IOMUX pins. LDO 4 powers the SD I/O bank and pull-ups; the card's own
 * 3.3 V comes through a P-FET whose gate is GPIO 45, active low (pulled down: on by default). Card detect
 * on GPIO 3 is not used (its pull-up hangs on the switched card supply on Rev D, on LDO 4 before). */
#define BOARD_SD_CLK        43
#define BOARD_SD_CMD        44
#define BOARD_SD_D0         39
#define BOARD_SD_D1         40
#define BOARD_SD_D2         41
#define BOARD_SD_D3         42
#define BOARD_SD_LDO_CHAN   4
#define BOARD_SD_PWR        45          /* low = card powered */

/* USB: the P4's high-speed OTG port feeds an FE1.1s 4-port hub (the four USB-A sockets); its reset, active low */
#define BOARD_USB_HUB_RST   21

/* Ethernet: IP101GRR, RMII data pins are the EMAC's own (TX_EN 49, TXD0 34, TXD1 35, CRS_DV 28, RXD0 29,
 * RXD1 30); the 50 MHz reference clock comes from the PHY. PHY address 1 (strap resistors). */
#define BOARD_ETH_MDC       31
#define BOARD_ETH_MDIO      52
#define BOARD_ETH_RESET     51
#define BOARD_ETH_CLOCK     50
#define BOARD_ETH_PHY_ADDR  1
