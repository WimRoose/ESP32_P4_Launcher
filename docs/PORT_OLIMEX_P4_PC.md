# Olimex ESP32-P4-PC

Board id `olimex_p4_pc` (BSP prefix `olx_`, release image `lx_olx.bin`). A small computer board rather than a handheld:
HDMI out, wired Ethernet, four USB-A ports and a headphone jack, and **no Wi-Fi and no built-in screen**. It runs the
launcher on an HDMI monitor or TV with a USB mouse, keyboard or gamepad, and gets the Store, updates and the time
over its Ethernet cable.

Status: **community board; HDMI, the SD card, the launcher and a game tested on the hardware** (2026-12-18,
chip v1.0, ESP-IDF 5.5.6, Ethernet getting an address and the Store's catalogue). The rest of
[Bring-up](#bring-up) (USB drives, audio on headphones, software restarts) still wants a run on the board.

## Board facts

Sources: Olimex's repository <https://github.com/OLIMEX/ESP32-P4-PC> (KiCad schematics of revisions B, C and D,
`HARDWARE/`; the user manual, `DOCUMENTS/`; the ESP-IDF demo `SOFTWARE/ESP-IDF/p4_board_demo`, whose
`components/esp-bsp` is a modified copy of Espressif's `esp32_p4_function_ev_board` BSP plus the `esp_lcd_lt8912b`
driver) and Zephyr's `boards/olimex/esp32p4_pc`. The P4's pin assignments are the same in revisions B, C and D.

| | Olimex ESP32-P4-PC |
|---|---|
| SoC | ESP32-P4NRW32, chip revision v1.3 on every published revision (360 MHz build, `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`) |
| Memory | 32 MB hex PSRAM at 200 MHz, 16 MB W25Q128JV flash (DIO, 40 MHz as Olimex flashes it) |
| Display | HDMI through a Lontium LT8912B (MIPI-DSI, 2 lanes at 1500 Mbps); I2C 0x48 / 0x49 / 0x4A; no reset or enable GPIO; hot-plug readable at 0x48 register 0xC1 bit 7 |
| Mode | 1280×720 at 60 Hz, Olimex's timing: 80 MHz pixel clock, H 1280 + 408 / 32 / 80, V 720 + 3 / 5 / 13, h+ v- |
| Touch | none |
| Radio | **none** (no ESP32-C6; Olimex: "ESP32-P4 chip has no WIFI nor Bluetooth") |
| Network | IP101GRR RMII Ethernet: MDC 31, MDIO 52, reset 51, 50 MHz clock from the PHY on GPIO 50, PHY address 1 |
| Audio | ES8311 at 0x18, I2S MCLK 13 / BCLK 12 / WS 10 / DOUT 9 / DIN 11, straight to the 3.5 mm jack: no amplifier, no speaker; CTIA headset microphone |
| I2C | one bus, SDA 7 / SCL 8: codec, HDMI bridge, HDMI DDC, DSI and CSI connectors; **no glitch filter** (below) |
| SD | slot 0, 4-bit, GPIO 39-44; LDO 4 for the I/O bank; card supply switched by GPIO 45 (active low, on by default); card detect GPIO 3 not used |
| USB | high-speed OTG port → FE1.1s 4-port hub (reset GPIO 21, active low) → four USB-A; USB-C = USB-Serial-JTAG (DevLink, flashing) |
| Console | UART0 (37/38) only on the UEXT connector: use `papp_dev.py bootlog` for the start-up log |
| Clock | no RTC chip: NTP over Ethernet, or DevLink, after each power-on |
| Buttons | BOOT on GPIO 35 is also RMII TXD1: not usable while Ethernet runs. None for the launcher |
| Battery | LiPo charger on the board; the VBAT/2 divider (GPIO 20) is behind solder jumpers, open as sold: not read |
| App pins (IRQ) | UEXT SPI/I2C: 4, 5, 22, 23, 53, 54 |

Do not copy these from Olimex's BSP copy: `BSP_POWER_AMP_IO` 53 (UEXT MOSI here, there is no amplifier),
`BSP_LCD_BACKLIGHT` 23 (UEXT SCL), `BSP_USB_POS/NEG` 20/19. Its `sdkconfig.defaults` also has the I2S data
pins swapped (`AUDIO_TEST_I2S_DOUT_GPIO=11`), but the code uses the BSP's, which match the schematic.

## What is different from the other boards

**No Wi-Fi: `BSP_CAP_NO_WIFI`.** A capability added for this board. With it:

- `lx_net_hosted_start` returns at once: esp_hosted is linked (lx_net and lx_loader need it) but never started.
- `lx_net` never starts a radio: `lx_net_has_wifi()` is false, scans find nothing, joins and SoftAP answer
  `ESP_ERR_NOT_SUPPORTED`, a `wifi.txt` copied from another board's card is ignored. An app's first NET call
  succeeds without a radio, so its sockets go over the Ethernet (the route is there once DHCP answers).
  ESP-NOW (`lx_net_radio_up`) answers `ESP_ERR_NOT_SUPPORTED`.
- Settings → **Network** (the Wi-Fi button's place) keeps the time zone, the file manager and network DevLink, and
  shows the Ethernet address; Scan, Forget, the network list and "ESP-NOW only" are hidden.
- First-start setup: the network step waits for a cable (or Skip), and moves on by itself when one is plugged in.
- The Store, Settings → Update and the clock say "plug in an Ethernet cable" instead of "connect to Wi-Fi".
- No Wi-Fi chip firmware: `lx_c6_update_supported()` is false, and `tools/make_release.py` (`NO_C6`) never
  puts a C6 offer in the release for it.
- Bluetooth: `BSP_CAP_C6_NO_BT` too, so Bluedroid runs only on a USB Bluetooth dongle.
- The app Wi-Fi picker (UI v4 `papp_ui_wifi`) shows "This board has no Wi-Fi" and returns 1 when the cable
  is connected, 0 when not.

**HDMI, not a panel.** The LT8912B takes RGB888 only. Letting the P4's DSI bridge expand RGB565 framebuffers
(`in_color_format` RGB565, `out_color_format` RGB888) gives a blue screen on the board (an underrun, per esp_lcd).
So the DPI scans out RGB888 as Olimex's demo does, and the framebuffers stay RGB565 the Waveshare RPi port's way
(`boards/waveshare_p4_rpi_dsi/board/board_display.c`): the launcher draws into two RGB565 shadow buffers and
`bsp_display_show` has the PPA convert one into the hidden RGB888 scan-out buffer, then switches to it. 5.5 MB of
RGB888 scan-out plus 3.7 MB of shadows in PSRAM. At boot (before the DPI starts) both PPA engines convert a test
pattern and blend is used if its bytes match SRM's: 15.9 ms per 1280x720 frame (SRM 33.5 ms); with the scan-out
running it took ~25 ms in a first test, so full-screen flips top out near 40 fps. The scan-out DMA (DW-GDMA) gets
the top AXI read priority (`axi_icm_ll_set_dw_gdma_qos_arbiter_prio`) so the PPA's traffic can't starve it.
The bridge's register sequence is Espressif's `esp_lcd_lt8912b` (Apache-2.0) as Olimex's demo runs it, written
over I2C in `board_display.c` so that the DPI panel and its two framebuffers stay the launcher's own. The bridge has
no reset line: the sequence runs at every start. No backlight: brightness and idle dimming do nothing on HDMI.

**I2C without a glitch filter.** `bsp_init` creates the bus with `glitch_ignore_cnt = 0`, as Olimex's demo does.
With 7 (the other boards' value) every transfer was still acknowledged, but bytes came out wrong both ways on this
bus (2.2K pull-ups, level shifters to each device): the LT8912B held wrong DDS and MIPI receiver settings
(0x49:0x1a, 0x27, 0x28, 0x42, 0x48, 0x52), its pixel clock recovery never locked, and the monitor saw no signal,
on most boots but not all. The DDS's frequency word (0x49:0x0c-0x0e, little endian) shows the lock: about
0x71c6xx = 80 MHz x 0x16C16 when it runs; stuck elsewhere or at 0x01ffffff when it doesn't.

1280×720 is the same size as the Tab5's landscape screen, so the home screen, the Store and the apps lay out as
they do there. The other modes in Olimex's driver (800×600, 1024×768, 1280×800, 1920×1080 at 30 Hz) would only need
other timing numbers in `board_pins.h`; there is no mode switching at run time, and EDID (readable at 0x50 on the
shared bus, per the schematic) is not read.

**No touch.** The home screen, Settings and the Store take a USB mouse (pointer and cursor), a keyboard or a
gamepad. All four USB-A ports are behind the board's high-speed hub, so the launcher's existing hub handling
applies (`lx_input_usb.c`: the root port runs at full speed once a high-speed hub is seen, since ESP-IDF has no
Transaction Translator): keyboards, mice and pads work; USB drives run at full speed.

**Audio** is a headphone output: the ES8311 drives the jack directly (`pa_pin` -1, no amplifier gain in the
volume curve). The microphone is a headset's (`BSP_CAP_MIC` is set; without a headset it records silence).

## Building

```
cd launcher
idf.py -B build_olimex_p4_pc -DLX_BOARD=olimex_p4_pc reconfigure build
idf.py -B build_olimex_p4_pc -p /dev/ttyACM0 flash
```

It builds alone, like the Elecrow (not in a family image): `launcher/build_olimex_p4_pc/launcher_olimex_p4_pc.bin`.
`make_release.py` picks it up as `lx_olx.bin` and `launcher_olimex_p4_pc_full.bin`.

## Bring-up

The first flash on the board, in this order (USB-C = DevLink; there is no UART on USB):

1. `python tools/papp_dev.py --port /dev/ttyACM0 bootlog`: look for `bsp_disp: LT8912B chip id ..`,
   `LT8912B HDMI out on, monitor connected`, `HDMI 1280x720@60`, `lx_hosted: no Wi-Fi companion`, the SD mount
   and `eth_ip101` getting an address.
2. `info`: board `olimex_p4_pc`, display `[1280,720]`, caps 53323 (0xD04B = SDCARD, DISPLAY, AUDIO, USB_HOST,
   MIC, C6_NO_BT, NO_WIFI; less a bit for whatever did not come up).
3. **Picture.** `shot home.png` shows what the launcher drew; the monitor must show the same. Check colours
   (red / blue not swapped: the Settings gear's blue, an emulator's title screen) and that nothing is shifted
   sideways. A wrong picture with a correct `shot` = the RGB565 → RGB888 conversion: see above for the fallback.
   No picture at all: read the DDS word above (a few `lt_read`s in a test build); a chip id other than `12 b2` or a
   register dump that differs from what `board_display.c` writes means the I2C bus corrupts transfers (see above).
   The bootlog's `MIPI input` line is read before the video starts (`hsync ffff` is normal there); try another monitor
   (720p at 80 MHz is not the CEA timing; most monitors take it, a few TVs may not), or Olimex's 800×600 timing.
4. **Software restart:** `reboot`, then the picture must come back (the bridge has no reset line).
5. **Ethernet:** `net` network self-test; Store opens, installs an app; Settings → Update finds the release;
   the clock is set from NTP.
6. **USB:** mouse cursor on the home screen, a keyboard's letters open the app search, a gamepad in an emulator,
   a USB stick at `/usb`. A Bluetooth dongle: Settings → Bluetooth.
7. **Audio:** headphones on the jack: the start chime, volume overlay, an emulator's sound.
8. **SD:** Settings → Unmount SD, take the card out and in, Mount SD (card power is switched on GPIO 45).
9. `python tests/board/smoke.py --port /dev/ttyACM0`.

Open points: the flash runs at 40 MHz as Olimex's demo (80 MHz probably works: try once the rest is known
good); an HDMI mode chosen at run time from the monitor's EDID; the battery reading for boards with the
BAT_SENS jumpers closed.
