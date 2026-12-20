# ESP32-P4 Launcher — Project Context

Launcher firmware for ESP32-P4 boards that loads **relocatable PAPP v2 apps** from the SD card into
PSRAM and runs them with a DLL-style interface layer. Successor to the PAPP concept in
`C:\ESPIDFprojects\RetroESP32_P4` (reference project: drivers, ports, history).

Design: `docs/ARCHITECTURE.md`. Plan + status: `docs/WORKPLAN.md` (history). Features and upgrades to pick from next: `docs/ROADMAP.md`. Which boards qualify (supported / community / retired): `docs/BOARD_SUPPORT.md`.

## Layout

```
launcher/                 ESP-IDF project (factory app; main.c + home.c = LVGL home screen + app folders + app search
                          (any folder, USB keyboard letter opens it) + red dot on the gear when an online update waits (quiet check, 12 h)
                          + start at boot (Settings "At boot" = search screen in pick mode, /sd/config/autostart.txt; 2.5 s
                          "Starting" screen, held touch/button/key = Quit or Start box; skipped after a crash or panic/WDT reset); store.c = the Store,
                          Settings top right: Unmount SD (web file manager stopped, bsp_sdcard_unmount = FatFS unmount with the SDMMC host
                          kept for the C6 + card power off; then Wait for a card (seen out, then in) or Back to launcher: the button says
                          Mount SD) and Shut down (USB ejected, SD unmounted, bsp_power_off: Tab5 = IOX2 P4 off pulse on battery; else
                          "Safe to switch off" + Restart, the 4.3" = hold its power button ~10 s); USB SD (usb_storage.c,
                          docs/USB_SD_STORAGE.md; Guition 4.3"/7" + Tab5) = restart into a USB drive mode on the DevLink port:
                          RTC request, app_main runs it right after bsp_init (no C6, DevLink or file users), FatFS detached
                          (lx_fat_sdcard_detach_for_usb), components/lx_usbd/lx_msc.c = TinyUSB MSC through ff_sdmmc_card_read/
                          _write (diskio_sdmmc's 4-bit -> 1-bit recovery: the v3.2 7" needs it), PID 0x82F1; back on the PC's
                          eject (+3 s) or a 2 s hold;
                          first home tile: categories, app pages, install/update/remove, Game data packs; home_ui.h = what it uses from home.c);
                          setup.c = first-start setup (docs/SETUP_PLAN.md): opens at boot with no apps and no config/setup.txt
                          (not after a crash): storage (SD / USB, folders made), time zone, network, clock, tips; Settings "Run setup";
                          `papp_dev.py setup [run N]`. crash_report.c = after an app's panic or watchdog reset, the next
                          boot writes /sd/crash_reports/<app>_crash_NNN.txt (free memory at launch, core dump PC/RA as app ELF
                          addresses, addr2line hint). Board: -DLX_BOARD=<id> (default guition_p4_43), or a family
boards/<family>/          One image per chip family (docs/MULTI_BOARD_PLAN.md): members.txt = the boards linked in, sdkconfig.board =
                          the family's (a member's own is only for its single build), board/ = umbrella component. p4v1_sdio = guition_p4_7,
                          m5stack_tab5, guition_p4_43, waveshare_p4_7b; p4v3_sdio = guition_p4_7_v3, guition_p4_43_v3, waveshare_p4_35
                          (400 MHz there, own build 360; Bluetooth on a USB dongle only, BSP_CAP_C6_NO_BT). elecrow_p4_aio (SPI C6) and olimex_p4_pc
                          (no C6) build alone. `idf.py -B build_p4v1_sdio -DLX_BOARD=p4v1_sdio build`: launcher/CMakeLists.txt makes
                          build/.../lx_members/board_<id> (IDF names components after folders) including each member's CMakeLists.
                          The image runs the board its project_name names ("launcher_<id>", "launcher" = guition_p4_43):
                          tools/board_image.py IMAGE BOARD OUT writes it (checksum + SHA-256 redone), make_release.py does it per member.
                          bsp_dispatch.c picks at the first bsp_* call and logs "bsp: board <id> (image ..., N boards linked)".
boards/<id>/board/        BSP implementation (component "board"; paths ${LX_BOARD_SRC_DIR}/..., so a family build can include its
                          CMakeLists); boards/<id>/sdkconfig.board. Each board's bsp_* get a prefix (bsp_board_rename.h forced in,
                          BSP_BOARD_PREFIX: g43_ g7_ tab5_ w7b_ w35_ eaio_ wrpi_ olx_) and components/bsp/board/bsp_board_table.c registers
                          them; a name two boards both define goes into bsp_board_rename.h. What used to be per-board Kconfig is
                          asked at run time: bsp_c6_sdio (C6 pins/clock/queues, lx_net_hosted_start right after bsp_init),
                          bsp_wifi_max_tx_qdbm, bsp_brownout_level, the camera config through the board table.
                          guition_p4_43 (4.3" 480x800, image "launcher"; guition_p4_43_v3 = same sources built for
                          rev v3.x chips, BOARD_CHIP_V3 picks the id), guition_p4_7 (7" 1024x600; guition_p4_7_v3 = v3.x chip, which comes with
                          the 2026 "New Panel" (rear label V2; some v1.x boards have it too: guition_p4_7 detects it at a power-on, kept in RTC memory
                          over restarts): other JD9165 table/timing (Guition's V2 demo: RGB565, 52 MHz) + COLMOD 0x55 (without it faint
                          vertical lines), reset GPIO 0; such boards are the newer JC1060P470C_I_W_Y: speaker amp on GPIO 11, not 20 (board_is_y),
                          C6 SDIO 10 MHz on both 7" images; battery = GPIO 53 via 68K/100K, IP5306 charger with no line to the P4:
                          without a cell the pin can read like a full one, so shown only with Settings "Battery" on, BSP_CAP_BATTERY_ASK), m5stack_tab5 (720x1280,
                          power rails on two PI4IOE5V6408 I2C expanders, esp_hosted 3.1.0 (branch feature/esp-hosted-3; the C6 keeps
                          the 2.12.13-lx1 firmware, M5Stack's stock 1.4.1 untested on 3.x, #48); Wi-Fi transmit power capped at 13 dBm
                          (bsp_wifi_max_tx_qdbm 52: at 20 dBm the supply dipped while joining = brownout / watchdog resets ~6 s
                          after start and a washed-out panel until a power cycle); INA226 battery + charging (board_power.c,
                          PWR interface); clip-on Tab5 Keyboard at 0x6D on I2C port 0, G0/G1 (board_keyboard.c, BSP_CAP_KEYBOARD);
                          BMI270 accelerometer = PAPP_ANALOG_ACCEL_X/Y/Z 16..18 via bsp_analog_read, started on an app's first read, board_imu.c;
                          SC202CS camera 1280x720 RAW8, board_camera.c: 24 MHz LEDC clock on GPIO 36, the backlight timer on the same
                          LEDC source; sensors/sc202cs = esp-video-components' newer driver + IPA file, README_LAUNCHER.md there),
                          waveshare_p4_rpi_dsi (RETIRED after 0.30.0, make_release.py RETIRED; example port: Waveshare dev kit + RPi Touch Display V1-style 800x480 panel: TC358762, ATTINY88
                          power/backlight at 0x45, FT5x06 touch; RGB565 shadow buffers converted to the RGB888 scan-out
                          by the PPA, docs/PORT_WAVESHARE_P4.md), elecrow_p4_aio (Elecrow All-in-one Starter Kit SEE00804D:
                          7" 1024x600 EK79007, scan direction on GPIO 32/33 = rotation 0, I2S amp without codec (software
                          volume), 1-bit SD, ADC button ladder, C6 over SPI full duplex (no release C6 image: that one is SDIO); SC2336 camera
                          1024x600 RAW8 on its own I2C (port 1, SDA 45 / SCL 46, not app pins), board_camera.c; untested,
                          docs/PORT_ELECROW_AIO.md), waveshare_p4_7b (Waveshare ESP32-P4-WIFI6-Touch-LCD-7B, Mallow's (youkorr)
                          port, untested by us: EK79007 1024x600 mounted upside down = display_rot 180 (lx_comp, lx_gfx and
                          papp_dev shot handle 180), GT911 points used as they come, SD/audio/C6 wired as the Waveshare 3.5",
                          v1.x chip; docs/PORT_WAVESHARE_7B.md), olimex_p4_pc (Olimex ESP32-P4-PC, HDMI + SD + a game tested: HDMI 1280x720
                          through an LT8912B on 2 DSI lanes (Espressif's esp_lcd_lt8912b sequence over I2C 0x48-0x4A in
                          board_display.c; RGB888 scan-out, RGB565 shadow buffers converted by the PPA as the Waveshare RPi
                          port: the DSI bridge's 565->888 gave a blue screen; scan-out DMA on top AXI read priority; I2C bus
                          with glitch_ignore_cnt 0: 7 corrupted the bridge's registers = no HDMI signal), no touch
                          (USB mouse), ES8311 to the headphone jack (no amp), IP101 Ethernet (PHY addr 1), USB hub reset GPIO 21,
                          SD card power GPIO 45 active low, v1.3 chip; no Wi-Fi: BSP_CAP_NO_WIFI; docs/PORT_OLIMEX_P4_PC.md)
components/bsp/           BSP contract (bsp.h) — the core only talks to hardware through it; bsp_fns.h = the X-list of the
                          board functions with their defaults (a new bsp.h function goes there and into bsp_board_rename.h),
                          bsp_dispatch.c forwards them to the board picked at start-up
components/papp_abi/      papp_abi.h — .papp v2 format + interfaces (shared with apps; no IDF includes)
components/lx_loader/     App Manager: loader, relocation, imports, services (SYS/MEM/FS/DISP/AUDI/INPT/THRD/UI/NET/BLE), teardown;
                          MEM v4 cache_autoload = L2 autoload over app PSRAM ranges (off at teardown, IDF's snapshot retaken);
                          MEM v2 code_alloc/code_free/code_sync = executable PSRAM for JITs (64 KB blocks mapped a second time
                          with EXEC; esp_mmu_map runs on an internal-stack helper task, it disables the caches);
                          lx_lpram.c = the P4's LP SRAM (0x5010xxxx, ~50x slower, IDF puts it in the heap as internal RAM): taken
                          out of the heap at boot and before each app (IDF's start-up holds some: on the Guition boards the main
                          task's stack), kept as private heaps for MEM v3 PAPP_MEM_LPRAM only (#38); never FAST memory or a stack;
                          NET (lx_svc_net.c) = Wi-Fi, sockets, TLS, HTTP(S) for apps: the first call holds the radio
                          for the run (lx_net_app_hold), every wait gives up on exit, teardown closes sockets and rejoins the saved network;
                          BLE = Bluedroid (dual mode) on the Guition boards, Tab5, Elecrow and waveshare_p4_rpi_dsi (CONFIG_BT_* in their
                          sdkconfig.board): lx_svc_ble_bd.c on the shared core lx_bt.c (stack started/stopped as jobs on the "lx_bt"
                          task, internal stack; users = app + speaker; controller = a USB Bluetooth dongle when plugged in and LE-capable,
                          else the C6 over esp_hosted VHCI (LE only; lx_bt.c fakes the C6's missing 0x1005/0x1004 replies); bonds in
                          Bluedroid's NVS store). lx_bt_usb.c = USB HCI transport (class E0/01/01: commands as control transfers,
                          events on interrupt IN, ACL on bulk); also the project's own ESP32 dongle (giltal/ESP32_BT_Dongle,
                          classic ESP32, controller-only, H4 on UART0) behind its CH34x/CP210x: 921600 8N1 set with the chip's
                          vendor requests, DTR/RTS off, H4 over the bulk endpoints (h4_feed), taken only after identify 0xFC7E
                          answers "LXBT" (other serial gadgets left alone); speaker + DualShock 4 together work; a dongle without LE (Bluetooth 1.x-3.0) gets LE answered by the transport
                          (Classic only; an old genuine CSR also gets its unknown start-up commands answered), answers features page 1
                          for counterfeit CSR8510s (0A12:0001, last page 0), board = master of every accepted link; the counterfeit
                          CSR8510 can't run a speaker + Classic pad together (an old genuine CSR does); Realtek RTL8761B(U) dongles get
                          their patch sent at every start (rtl_load: linux-firmware's file in third_party/rtl_bt, embedded on
                          Bluedroid boards; epatch parsed on the board, 0xFC20 pieces, RAM only), other Realtek chips don't. lx_bt_pads.c = Bluetooth gamepads on the dongle: Classic HID host +
                          own HID-over-GATT client for BLE pads (/sd/config/bt_pads.txt; same Settings screen); lx_bt.c fans
                          Bluedroid's single GAP BLE / GATTC callbacks out to slots. DevLink `bt` (papp_dev.py bt status|scan|
                          pair|speaker..) = test aid; -DLX_BT_TESTPAD=1 build = board poses as a BLE pad (lx_bt_testpad.c).
                          lx_bt_speaker.c = A2DP source to a speaker/headphones: home Settings "Speaker"
                          screen (scan, pick, connect, forget), /sd/config/bt_speaker.txt, calls after 10/20/40 s then every 60 s
                          (with a pad connected: 2.5 s pages every 30/60/120 s, only after 20 s without pad input: a page
                          stops all LE data on the CSR; pads are never cut off); lx_audio_set_tap sends the
                          mixer's output there (resampled 48 kHz -> A2DP rate, master volume in software) and silence to the codec.
                          NimBLE (lx_svc_ble.c) remains for boards that pick it: host starts on the first call and stops at teardown,
                          a C6 on 1.x firmware (stock Tab5) runs its controller from boot; bonds in /sd/config/ble_bonds.bin.
                          The slot is NULL on the Waveshare 3.5"'s own build (its family image: USB dongle only); BLE v2 = pairing;
                          FS v2 = stat/rename/rmdir/opendir (closed at teardown); SYS v5 = random; USBH (lx_svc_usbh.c) = raw USB host
                          client (USBH v3 includes isochronous transfers); MICR (lx_svc_mic.c) = exclusive onboard/USB microphone
                          capture, actual sample rate returned by open; PWR (lx_svc_pwr.c) = battery, charging back on at teardown; HIDD (components/lx_usbd, TinyUSB pinned) =
                          USB-C as the app's HID device: DevLink paused, the FS OTG takes PHY 0; a boot after a crash with it taken
                          resets the USB units (RTC mark); IRQ (lx_svc_irq.c) = free header pins (bsp_app_gpio_mask per board) +
                          gptimers, interrupts on the app's core: GPIO line 1 = core 0, line 2 = core 1 (IDF's ISR service has line 0),
                          allocated/freed on a task pinned to the core; deferred (event ring, wait) or direct (app's PAPP_FAST code in
                          the ISR, FAST must be in SRAM); PAPP_IRQ_AWAKE = priority-1 spinner on the core (an idle core on a v1.x chip takes
                          ~17 us longer to enter an ISR; not on v3.x); ARCHITECTURE §7.9;
                          CODC (lx_svc_codec.c) = decoders (open/send/receive_frame|receive_audio/flush/close, cores 1|2): MP3 + AAC
                          built in (esp_audio_codec 2.5.0, ~200 KB), H.264 = codec module /sd/launcher/codecs/h264.papp (apps/codecs/h264:
                          FFmpeg 7.1.1, LGPL; papp_build --module, module_crt0.c, libc_glue -DPAPP_MODULE = own reent per thread),
                          loaded by lx_module_load (lx_app.c) on the first open, unloaded at teardown; + hardware JPEG info/decode/
                          encode in RGB565 (bounce buffers, engines per run; decode needs sizes that are multiples of 8); CODC v2 demux_* = lx_demux.c,
                          set_speed = less deblocking (module table caps PAPP_CODEC_MOD_SPEED; the player raises it when frames come out late)
                          (MP4/MOV/M4A, MP3, ADTS -> packets for the decoders, seek, tags + cover; 4 per app, closed at teardown); DISP v5 blit_yuv = I420 frame -> PPA YUV420 (packed
                          "U Y Y / V Y Y" lines, repacked by the CPU) -> RGB565 scaled into the surface (lx_comp_blit_yuv); §7.11;
                          ESPN (lx_svc_espn.c) = ESP-NOW in the C6: needs the launcher's own C6 firmware ("2.12.13-lx1" =
                          esp_hosted's slave + c6_ext/lx_espnow_c6.c, built by tools/build_c6_fw.py), carried by esp_hosted's
                          peer data messages (lx_net/lx_espnow.c, protocol lx_espnow_proto.h); C6 calls on task "lx_espn",
                          send = queued, recv/sent rings; lx_c6_query probes it (HELLO) and adds "-lx1" to the version; §7.12
components/fatfs/         copy of IDF 5.5.6's fatfs with exFAT on (FF_FS_EXFAT 1, + FF_USE_LABEL fix) and GPT (FF_LBA64 1: GET_SECTOR_COUNT writes an LBA_t): overrides IDF's;
                          diskio_sdmmc.c: a 4-bit SD transfer that times out moves the card to 1-bit (CMD12 + ACMD6, no
                          re-init or controller reset: the C6 shares it) until reboot (v3.2 7" with bad D1-D3);
                          ff_sdmmc_bus_width() / ff_sdmmc_bus_fell_back() = home SD panel "SD Card (4-bit)" (orange
                          "(1-bit)" after a fallback), Settings "(1-bit, 4-bit failed)", DevLink info sd_bits / sd_1bit;
                          README_LAUNCHER.md = the changes, to redo when moving to another IDF version
components/lx_devlink/    DevLink: framed protocol over USB-Serial-JTAG (devlink_proto.h); CONFIG_LX_DEVLINK_TCP (built in) = the same over
                          the network on port 3234, only while Settings -> Wi-Fi -> DevLink is on (off by default, /sd/config/devlink.txt): 6-digit PIN in NVS (`papp_dev.py pin` reads it over USB),
                          `papp_dev.py --host IP [--token PIN | PAPP_DEVLINK_TOKEN]`; 10 s to send the PIN, lockouts after 5 wrong ones
                          double from 1 min to 1 h; keeps Wi-Fi up while apps run
components/lx_common/     crc32, launcher version; lx_zip = zipped ROMs (central directory + the chip ROM's miniz tinfl):
                          an app opening "dir/X.nes" that isn't there gets the .nes member of "dir/X.zip" (lx_services.c
                          fs_open/fs_size): unpacked into PSRAM behind fopencookie, or for .gba/too big into
                          /sd/launcher/zipcache (latest only, source.txt = what it holds); lx_ui's browser lists .zip for
                          emulators whose extensions lack it and hands over the virtual name (saves follow it, recents keep the .zip)
components/lx_gfx/        software drawing + 8x16 font for launcher screens (rotation-aware)
components/lx_comp/       compositor: app surfaces → PPA scale/rotate → panel; launcher screens draw via it;
                          present is async with 2 buffers (task "lx_present" scales + flips while the app runs;
                          present_ext copies the app's frame into the spare buffer first), synchronous with 1 buffer;
                          HOME menu "Show FPS" (/sd/config/show_fps.txt) = the app's presents per second drawn into the panel
                          framebuffer after the PPA (lx_gfx, cache lines of those rows dropped first), nothing when off
components/lx_audio/      audio engine: per-stream rings → resample → mix → BSP codec (fixed rate)
components/lx_ui/         launcher-drawn screens for apps: content browser (pick_file; PAPP_PICK_FILES_F = file manager mode: reopens on its last pick until reboot (apps/files: Files, "Open with <app>" = UI v5 open_app by extension or ROM folder); <root>/gamenames.txt "mslug=Metal Slug" = the
                          names shown, sorted and searched: the Neo Geo set, SDcard/roms/neogeo, downloaded by the Store) + message box; UI v4 wifi() = Wi-Fi picker
                          (scan list, password keyboard, joins with lx_net_connect = saved to wifi.txt; lx_net_restore on fail/cancel);
                          UI v5 open_app(app id | /sd/apps path, arg) / open_store(id) = hand-off: queued + checked (lx_app.c), app exits
                          PAPP_EXIT_OPEN_APP, app manager starts the next one (or home opens the Store page); ARCHITECTURE §8.2
components/lx_input/      input manager: USB HID gamepads/keyboards, XInput (Xbox 360) pads (lx_input_xinput) + Xbox One / Series pads (GIP: lx_gip.c, same client; host test tests/host/test_gip_parse.py) + board buttons (merged into P1) → players + event queue; HOME chord;
                          USB hubs (CONFIG_USB_HOST_HUBS_SUPPORTED, every board): no TT in IDF, so lx_input_usb.c wraps hcd_port_command
                          to put the root port at full speed once a high-speed hub was seen, else high speed for USB drives (FSLS only, 30 MHz clock, frint 29999, UTMI fc_06 FS EOP + LS preamble bits);
                          lx_hid_parse = HID descriptor parser; lx_padmap = per-pad button mapping as text on the card:
                          /sd/config/gamepads_mine.txt (Map controller) wins over /sd/config/gamepads.txt (shared database,
                          SDcard/config/gamepads.txt, downloaded by the Store); NVS "padmap" = pre-0.23, read-only fallback;
                          0.38 (docs/GAMEPAD_PLAN.md): axes by role, kinds (flight stick/throttle/wheel/Wii; a throttle joins
                          the stick's player), INPT v4 joystick/motion/rumble, INPT v5 wheel range/force/spring, INPT v6 mouse (USB mice + receivers'
                          mouse parts, hid_mouse_parse; papp_input_mouse; DevLink input mouse) (Logitech G25 & co: native-mode switch
                          + lg4ff commands in lx_input_usb.c; gamepads.txt range=/spring=; Map controller = Rotation + Force strength,
                          the strength scales apps' forces; DevLink input range|force|spring), output task lx_padout (rumble + lights: Sony,
                          Switch, XInput, Wii), lx_pad_wii.c, gamepads.txt kind=/pic=/axis remaps; pictures in /sd/config/pads
                          (tools/make_pad_pictures.py -> SDcard/config/pads, Store "pads") shown by Map controller;
                          lx_input's pad tables are in PSRAM (internal RAM is short at start-up on v1.x chips)
components/lx_update/     self-update from /sd/update/launcher.bin + rollback confirm; online update (latest2.json, else latest.json: that one stays <= 4095 bytes for launchers <= 0.38, old boards only);
                          lx_layout.c = one-time move from the pre-0.38 table (factory + 3 MB slots) to launcher/partitions.csv
                          (two 6.5 MB slots, ota_0 at 0x20000), after the confirm; DevLink info slot/slot_size shows which;
                          tests/host/test_layout.py = its table vs the csv; latest.json "boards_big" = what 0.38+ on the new
                          layout installs, "boards" = old launchers (a bridge <= 3 MB release once images grow: make_release --bridge);
                          lx_appstore = app catalogue for the Store (apps.json on the "apps" release; icons cached in /sd/launcher/store;
                          codec modules: an app's "needs" installs them in /sd/launcher/codecs, a fetch updates the ones there)
components/lx_net/        Wi-Fi station, NTP, time zone via the ESP32-C6 (esp_hosted 3.1.0 on the Guition boards and the Tab5 (branch
                          feature/esp-hosted-3; 3.x hosts speak to the 2.12.13-lx1 C6 firmware, LX_C6_FW_VERSION; the Elecrow (SPI) and the
                          Waveshare 3.5" too, on test images, their C6 keeps its own 2.x SPI / 1.4 firmware), 2.12.13 on waveshare_p4_rpi_dsi); a C6 update takes ~3.5 min at the 7"'s 10 MHz SDIO;
                          lx_c6 = the C6's firmware: version (DevLink info c6_fw) and update from /sd/update/c6.bin or the release;
                          saved network = /sd/config/wifi.txt (ssid=/password= lines; NVS "net" = pre-0.24, moved to the card at boot)
                          join = all-channel scan, strongest AP of the SSID (mesh/repeaters share one); no address 20 s after joining = rejoin;
                          Settings -> Wi-Fi "ESP-NOW only" (NVS "espnow_only", from the next boot; docs/ESP_NOW_ONLY.md) = no scan, join or
                          reconnect, NET scan/join/SoftAP refused, ESPN start(channel) gets that channel (else an error);
                          BSP_CAP_NO_WIFI (a board without a C6: Olimex ESP32-P4-PC) = esp_hosted never started, lx_net_has_wifi()
                          false: no radio, scans/joins/SoftAP refused, apps' NET hold succeeds (sockets over the Ethernet); home
                          Settings "Network" (no scan/ESP-NOW), setup waits for a cable, no C6 update (make_release NO_C6)
components/eth_ip101/     IP101 RMII Ethernet on the P4's EMAC (bsp_ethernet_init/_info, weak defaults in components/bsp): Elecrow AIO
                          and the Guition 7" (RJ45; pins as Espressif's P4 Function EV board: MDC 31, MDIO 52, reset 51, clock 50);
                          DHCP, route preferred over Wi-Fi; DNS servers per interface (CONFIG_ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF: unplugged = the Wi-Fi's again, `net` shows "dns in use"); esp_eth_start on its own task (no cable = 4 s auto-negotiation)
components/lx_usbdisk/    USB drives at /usb, /usb1../usb3 (apps may say /usb0 for /usb: lx_path_usb0 in the services' path entries; docs/USB_DRIVES.md): espressif/usb_host_msc + our own FatFS mount (16 KB transfers,
                          a pulled stick fails at once); one drive at a time; file browser USB button (F2), home SD panel line,
                          Settings line + Eject, /usb/update/launcher.bin, web file manager, DevLink info usb_drive. The USB port
                          runs at high speed until a high-speed hub arrives (enumeration filter turns it away, port at full
                          speed until empty; /sd/config/usb_full_speed.txt = always full speed), lx_input_usb.c
components/lx_web/        Wi-Fi file manager: web page for the SD card, on request, with a PIN per start
papp-sdk/                 App SDK: include/papp/papp.h, runtime/ (crt0, libc glue), ld/papp.ld,
                          tools/papp_build.py, tools/papp_pack.py. App version: apps/<app>/version.txt
                          (beside the first source or the build.py) -> PAPP_APP_VERSION in the manifest
apps/                     Test/demo apps (hello, libc_test, gfx_demo: DISP test, args w h mode secs bufs;
                          audio_test: AUDI test, args mix|cycles|block; input_test: INPT event log, arg secs;
                          thread_test: THRD test (--libc), args all|leave|exit|spin;
                          fast_bench: PSRAM vs FAST (internal SRAM) placement benchmark, arg rounds;
                          browse_test: UI browser test, args root exts save_dir picks;
                          net_test: NET test (--libc), args all|serve|ap|hang|join ssid pass [url]|fetch url [method] [body];
                          ble_test: BLE test (--libc), args periph [secs]|scan [secs]|central [name] [secs]|hang;
                          periph = "gution-p4" for ESP32P4_Gution4_7project/tools/ble_client.py;
                          ppa_test: DISP v4 blit/fill self-check against a CPU model (--libc), exit code = failures;
                          espnow_test: ESPN between two boards (--libc), args info|pong [secs]|ping [count] [size]|
                          flood [secs] [size] (+ channel, enc, rate=N)|say text [n]|remote what mode level led [msg]|hang: run pong on one board, ping/flood on the other;
                          irq_test: IRQ test (--libc), args all|leave|hang [pin]: toggles a free pin (no wiring, it sees its own
                          edges); codec_test: blit_yuv vs a CPU model + JPEG round trips and timings + the decoders on /sd/codec_test
                          media (make_media.py, transcode.ps1 = Windows Media Foundation encodes MP3/M4A/MP4, mp4_to_packets.py)
                          (--libc), arg secs, not in the Store (apps/store.json "store": false, as Controller test) — the other test apps are
                          PAPP_MF_HIDDEN: shown on the home screen only with Settings → Show developer apps;
                          player = Media Player (tool.player, CODC v2 0.40+, not in the Store yet): MP4/MOV/M4V
                          (H.264) + M4A/MP3/AAC; reader / audio / video threads (video draws at once, main presents when due), clock pulled to the audio, video-sized
                          surface + PPA-scaled control bars; args <file> [secs] [seek=S] [pause=S]; docs/MEDIA_PLAN.md
                          camera = Camera (tool.camera, Store Tools, CAM 0.39+): preview, touch buttons shutter / record / close /
                          settings or A / Y / B / X, /sd/DCIM IMG_nnnn.jpg + VID_nnnn.mp4 (+ the mic as AAC: bsp_audio_in_*, task lx_mic); settings panel (edu_ui at 1024x600, drawn
                          into its own buffer, one ARGB8888 PPA blend a frame): Picture = CAM v2 controls (lx_camctl.c: esp_video's
                          ISP hook rescales the AE statistics for EV, overrides exposure / WB / colour), Video = size, quality, sound,
                          photo quality, mirror, fill, grid; /sd/config/camera.txt; message box without CAM or camera; test args in main.c)
apps/education/<app>/     Education apps for students (ids edu.*): `python apps/education/build.py` (build_all runs it too)
                          builds them into build/education and copies .papp + icon to SDcard/apps/Education/<app>/ (committed;
                          the "Education" home screen folder, icon from apps/common/icons/folder_education.png). Also in the Store
                          (category education, folder Education; make_apps_release reads build/education too). common/edu_ui.c (linked into each):
                          touch UI on an 800x480 surface, log panel, the remotes' shared state + Control screen.
                          ble_remote = BLE Remote, the Gution BLE demo ("gution-p4": control service mode/level/led/msg + Nordic
                          UART console, same protocol as ESP32P4_Gution4_7project's GutionTerminal); wifi_remote = Wi-Fi Remote,
                          web server on port 80 (page, GET/POST /state in the Gution JSON, GET /set?level=..), hotspot
                          "P4-Remote-xxxx" (password p4remote) when there is no network or on the Hotspot button; Network button /
                          "Choose network" = the launcher's Wi-Fi picker (papp_ui_wifi)
                          sprite_demo = Sprite Demo: pad moves a 64x96 spaceship sprite over a space background, drawn by the PPA
                          (DISP v4 papp_disp_blit: RGB565 on magenta = key colour, or ARGB8888 with glow); modes Key on / Key off
                          (the whole magenta rectangle) / Alpha (radio buttons or A); the ship faces where it flies (quarter turns;
                          down = MIRROR_Y), L1/R1 = size 1/2x..2x in 1/16 steps; clear = papp_disp_fill; 3x zoom box; X exits.
                          cpu_blit = the same in software for older launchers. Dirty rectangles per buffer (edu_ui ui_begin_keep +
                          ui_pixels) for 30 fps on the 7"
                          lvgl_demo = LVGL Demo: the app links its own LVGL 9.6.1 (launcher/managed_components/lvgl__lvgl,
                          lv_conf.h beside main.c; edubuild.lvgl() adds the sources); LVGL draws straight into a 1-buffer
                          800x480 surface (direct mode), touch = pointer, pad + USB keyboard = keypad (one group per tab).
                          Tabs Widgets (slider/arc/switch/LED/button/dropdown colour/dark theme) / Chart / Text (lv_keyboard)
                          life = Game of Life (64x44 wrapping grid, touch draws, patterns); mandel_race = Mandelbrot timed
                          1 core / 2 cores / 2 cores + FAST / fixed point (workers at PAPP_PRIO_NORMAL: a HIGH one on the
                          main thread's core starves it before it starts the 2nd worker); synth = 2-octave multi-touch
                          keyboard, 5 waves, echo, scope + 512-point FFT (audio thread, 32 kHz); paint = multi-touch
                          canvas, flood fill, undo, BMP save/open in /sd/pictures (arg selftest); physics = balls as
                          ARGB8888 PPA blits (papp_disp_fill clears the box; CPU fallback), energy bar; dashboard =
                          LVGL tiles + chart: Wi-Fi RSSI/networks, BLE devices, free memory from a measuring thread,
                          Record = CSV in /sd/logs; espnow_remote = ESP-NOW Remote (ESPN, 0.39 + C6 "-lx1"): the remote
                          state shared by every board on the channel (broadcast "LXRS" state, highest rev wins; "LXRC" node
                          command, "LXRH" hello, other packets = node text), Nodes tab. Plan and ideas: docs/EDUCATION_PLAN.md
apps/<emu>/               Emulators, cores copied from RetroESP32_P4, each with a build.py:
                          nes (own glue), gb+gbc, sms+gg+col, pce, a78, spectrum, genesis, snes, lynx (C++),
                          a26 (C++), a800 (C++), neogeo. No args = ROM browser, or `-- <rom> [resume]`.
                          gba = gpSP (github.com/midworld/gpsp @3f112ae, RV32 JIT in core/riscv/, libretro core,
                          frontend gba_run.c on the odroid shim): JIT code in MEM v2 code memory (launcher >= 0.29.1),
                          else the interpreter; ROM paged in 32 KB pages (buffer = free PSRAM - 7 MB); BIOS optional
                          /sd/roms/gba/gba_bios.bin; saves .srm/.sav in /sd/odroid/data/gba; files nojit / romlimit / maxskip
                          there = debug switches. gpSP auto frameskip, fed by the audio ring level (odroid_audio_queued_ms < 30 ms),
                          at most 2 frames skipped in a row (gpsp_frameskip_max; gpSP had 30: Doom II, which emulates at ~45 fps,
                          showed 2 fps). The 5 s log line has fps, frames shown, ROM pages read and JIT flushes. Needs CONFIG_FATFS_USE_FASTSEEK (paging). In internal SRAM (PAPP_FAST_BSS, 128 KB): GBA iwram and the first 64 KB chunk of RAM JIT code (code chunks 64 KB; needs launcher >= 0.29.2, whose code_sync takes the FAST region; file nofastjit = off): Doom II 42 -> 47 fps; GBA_BENCH=1 or =JIT_DETAIL,INSTRET builds the profiler (5 s log lines). core/ patches: memalign'd
                          gamepak blocks, 32 KB aligned stdio buffer + seek return value in vfs_implementation.c
                          `python apps/build_all.py [name ...]` builds every app with a build.py
apps/netsurf/             NetSurf 3.11 web browser from upstream source (README.md: sources, patches marked NETSURF_PAPP,
                          controls); libnsfb surface on DISP, http(s) fetcher on NET (2 workers), stb_image PNG/JPEG, SVG via
                          libsvgtiny + expat + own path plotter; JavaScript = QuickJS (src/quickjs, quickjs-ng 0.18) under NetSurf's
                          Duktape DOM bindings through qjs/duk_qjs.c (Duktape's C API on QuickJS; build.py --duktape = the old engine),
                          module scripts skipped; gen/ = host-tool output (tools/regen.sh);
                          heap = -DPAPP_HEAP_ARENA_MB (SDK libc_glue: TLSF in PSRAM, runtime/tlsf; newlib's nano malloc went quadratic)
apps/common/odroid/       RetroESP32 odroid_* / app_common / FreeRTOS / ESP-IDF shims on the SDK, so the cores
                          and their *_run.c build unchanged; emu_main.c (browser → EMU_RUN; Exit game → PAPP_EXIT_RELAUNCH = back to the browser), emubuild.py;
                          in-game menu = odroid_menu.h (odroid_emu_menu / odroid_emu_volume, drawn by the launcher like
                          the HOME menu; NES has the same items in its own glue). X or the left screen edge = menu,
                          Y or the right edge = volume (the launcher's master volume); SNES, Genesis, Neo Geo set
                          odroid_input_xy_menu_disable (X/Y are game buttons): edges only
apps/common/icons/        88x88 icons of the emulator apps (emubuild copies <app>.png)
apps/descent/             Descent (ChocolateDescent @03cfb6e, D1, C++; p4_*.cpp glue): data in /sd/roms/descent (PC 1.0 / 1.4 / 1.5:
                          1.0 = [P4] patches: bitmaps.bin table parser, 555-string text); music = the .hmq songs with the
                          game's .bnk FM banks on an OPL-style FM synth in p4_music.cpp (~18% of a core; Opal took ~60-90%)
apps/common/v1compat/     v1 `app_services_t` host on the SDK + v1build.py: the RetroESP32 v1 PSRAM games
                          doom, opentyrian, quake, duke3d build with their own glue unchanged; frames go to the PPA without a copy (DISP v3 `present_ext`)
tools/papp_dev.py         DevLink host tool
tools/perf_bench.py       Benchmark (apps/perf_bench: CoreMark, PSRAM/SRAM bandwidth+latency, PPA, e3d 3D engine), screen on/off,
                          per board -> build/perf_bench/report.md; results v1.x vs v3.2: docs/BENCHMARK_V1_V3.md.
                          No build.py (not in build_all / the Store). PIE: v1.x = -march .._xesppie, v3.x = .._xespv (other
                          encodings: each faults on the other generation; SYS v4 papp_chip_rev() = major*100+minor tells
                          apps which, -1 before 0.33). e3d builds its SIMD set twice (e3d_simd_pie.c / _espv.c) and picks
                          one at e3d_create: one .papp for both. perf_bench = engine in C (-DE3D_NO_SIMD), perf_bench_simd
tools/make_pad_pictures.py  Controller pictures by layout family + button positions -> SDcard/config/pads (Pillow)
tools/fetch_esp_hosted.py esp_hosted 3.x into third_party/espressif__esp_hosted (not in git; run by launcher/CMakeLists.txt): the
                          component manager can't unpack 3.x on Windows (paths over 260 chars); 3.x boards use it by override_path;
                          then applies third_party/esp_hosted_patches/*.patch in name order (0001 = Mallow's Ortho RX V6 options,
                          all off by default; a patch change = fresh unpack from the cached zip). -DLX_C6_FW_OVERRIDE=3.1.0 = test
                          launcher that installs a 3.x C6 image (build/c6_fw3/cp, not in git; no ESP-NOW there yet)
tools/build_c6_fw.py      C6 firmware matching a board's esp_hosted (2.12.13 for a 3.x board) + the launcher's c6_ext/ (ESP-NOW) ->
                          build/c6_fw/c6_<version>-lx<n>.bin (make_release adds it); install by hand: papp_dev put it to
                          /sd/update/<file>, then `papp_dev.py c6 update /sd/update/<file>` (board restarts; `c6` = status)
tools/make_release.py     Release files: lx_<short>.bin per board (Settings → Update; a family member's = the family image with its
                          name, SHORT = the names) + launcher_<id>_full.bin (first install at 0x0, ESP Tool web page) + latest2.json
                          (0.48+ read it first: all boards, C6 offers) + latest.json (<= 4095 bytes for launchers <= 0.38: the
                          boards in OLD_LAUNCHER_BOARDS, C6 offers trimmed), prints the gh command
tools/make_apps_release.py  Catalogue for the Store from build/apps + community/ (+ apps/store.json: category and one-line
                          description of each app): apps.json + .papp + icons; --publish uploads
                          them to the "apps" pre-release (bump the app's version.txt first). --base + /sd/update/apps_url.txt
                          = test from a local server. --publish refuses unless community/, apps/store.json and gamepads.txt
                          match origin/main (committed) and no published app would vanish or go back a version (--force).
                          CI (.github/workflows/store.yml): a push to main changing community/, apps/store.json or
                          gamepads.txt runs --keep-apps --publish (project apps kept as published; their new versions still need a PC)
community/<dir>/          Community apps (PR with .papp + icon.png + app.json, no source): tools/community.py checks them
                          (.github/workflows/community.yml on PRs); catalogue "community" list, installed into its category's folder (CATEGORY_FOLDER; none = Community), not in Install all
SDcard/                   Starter card for new users (README.md): shareable game data, config/gamepads.txt, ROM folders.
                          Its .gitignore is an allow-list: ROMs, BIOS, saves and commercial data put there stay local
mechanical/               3D prints: 70° screw-on desk legs for the 7" board (M2.5 standoffs): .f3d, STEP, STL +
                          fusion_build_legs.py (Fusion script that builds them)
tests/host/test_reloc.py  Host relocation equivalence test
tests/board/smoke.py      Board regression: relocation test, test apps, crash record
```

## Environment

- ESP-IDF v5.5.6 at `C:\Users\97254\esp\v5.5.6\esp-idf` (5.5.2 still installed beside it); in PowerShell: `. .\tools\idf_env.ps1`
- Python with pyserial + pyelftools: `C:\Users\97254\.espressif\python_env\idf5.5_py3.12_env\Scripts\python.exe`
- Boards (chip rev v1.x, `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`, except the v3.2 7" `guition_p4_7_v3` on **COM6**); USB-Serial-JTAG belongs to DevLink, UART0 is the text console:
  Guition 4.3" `guition_p4_43` on **COM9** (build in `launcher/build`), Guition 7" JC1060P470C `guition_p4_7` on **COM10**
  (`idf.py -B build_guition_p4_7 -DLX_BOARD=guition_p4_7 -p COM10 build flash`). Porting: `docs/PORTING_GUIDE.md`.
  M5Stack Tab5 `m5stack_tab5` on **COM15** (`-B build_m5stack_tab5`; image "launcher_m5stack_tab5").
  Waveshare `waveshare_p4_rpi_dsi` (`-B build_waveshare_p4_rpi_dsi`; image "launcher_waveshare_p4_rpi_dsi"), tested on Linux:
  /dev/ttyACM0 = CH343 UART console and flashing, /dev/ttyACM1 = USB-Serial-JTAG (DevLink). Open the console without
  changing DTR/RTS (that resets the board); USB host works on the lower USB-A port only (no hub TT in IDF).
  `managed_components/` is shared: after building another board or family, add `reconfigure`.
  Releases ship the family images: build `p4v1_sdio`, `p4v3_sdio`, `elecrow_p4_aio` and `olimex_p4_pc` (each in launcher/build_<id>);
  a family copy for one board = `python tools/board_image.py launcher/build_p4v1_sdio/launcher_p4v1_sdio.bin guition_p4_7 out.bin`,
  flashed at 0x20000 (ota_0; check `info` slot: a board on ota_1 boots that one).
  esp_hosted's options live in each board's sdkconfig.board: 2.x and 3.x names differ (3.x: ESP_HOSTED_HOST_*, docs in
  the package's docs/migration.md) and an unknown name is only a configure warning, so code never tests esp_hosted's own
  names for features: Bluetooth = LX_BT_BLUEDROID / LX_BT_NIMBLE (components/lx_loader/CMakeLists.txt). A 3.x board needs
  CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM (else ~60 KB more internal RAM: SDIO receive staging).
  launcher/CMakeLists.txt turns off the component manager's new-version check (newer esp_hosted releases broke configure).
  Every managed component is pinned to an exact version in the idf_component.yml files (dependencies.lock is not in git,
  it differs per board): a self-built launcher matches the release. Other ESP-IDF versions get a configure warning. 5.5.6 since launcher 0.25.3 (v3.x chips need >= 5.5.5).
  `papp_dev.py bootlog` shows what the board logged before DevLink came up (bring-up of a new board).

## Dev loop (works without touching the board)

```powershell
cd launcher; idf.py -p COM9 build flash; cd ..                     # launcher (only when it changes)
python papp-sdk\tools\papp_build.py --name hello --src apps\hello\main.c [--libc]
python tools\papp_dev.py --port COM9 deploy build\apps\hello\hello.papp --timeout 20 -- arg1
python tools\papp_dev.py --port COM9 crash --elf build\apps\hello\hello.elf    # after a panic reboot
python tests\host\test_reloc.py                                               # packer/relocator check
```

Apps in `/sd/apps/<dir>/<file>.papp` appear on the home screen; a directory there with no `.papp` is a folder of apps (its own `icon.png` optional)
(`/sd/apps/<folder>/<dir>/<file>.papp`, one level; `deploy` finds an app moved into one). Icon: an `icon.png` in the app's source
folder (PNG, square, best 88x88, transparency OK; corners are rounded by the launcher) is copied by
`papp_build.py` and uploaded by `deploy` to `/sd/apps/<dir>/icon.png`; without one the tile shows the initial.
`deploy` into a folder also uploads the folder's icon (`apps/common/icons/folder_<folder>.png`) when the folder has none. Every `papp_dev.py`
command also sets the board clock from the PC (`--no-time` skips it; `info` shows `time` and `rtc`).
`deploy` = upload to `/sd/apps/<name>/<name>.papp` → run → stream logs → exit code of the app
(124 timeout). `shot out.png` = screenshot of the visible framebuffer, in landscape (open it to see
the screen). Other commands: `info ls stat put get rm mkdir mv run stop status log reboot crash-clear`;
`net [--quick|--scan]` = network self-test on the board (link, pings, TCP, DNS, nearby networks).
`display off|on` = panel scan-out + backlight (bsp_display_scanout, Guition 7" only): no LCD refresh reads from PSRAM.
Input without touching the board: `input state [--watch 10]`, `input pad A+START [--hold ms]`,
`input key ENTER`, `input text "hi"`, or timed during a run: `deploy app.papp --inject 500:pad:A --inject 900:text:hi`.

## Rules

- Apps never include ESP-IDF headers; launcher core never includes board headers.
- New interface functions are **appended** and the interface version bumped; breaking change = new id.
- Every service entry point uses `SVC_ENTER/SVC_LEAVE` (forced stop waits for it) and tracks what it
  creates so teardown can reclaim it.
- SD transfers need DMA buffers aligned to the PSRAM cache line (LX_CACHE_LINE: 128 bytes since 0.47, CONFIG_CACHE_L2_CACHE_LINE_128B;
  esp_cache_msync refuses ranges not aligned to it and syncs nothing; apps: PAPP_CACHE_LINE), or they run a sector at a time at 1.5 MB/s: launcher code that
  reads whole files uses `lx_file_fast_io` (free its buffer after `fclose`).
- `CONFIG_LX_APP_TEST_BASE_SHIFT_PAGES` must be 0 in normal builds (relocation test aid).
- Flash writes (NVS, OTA) must run on a task with an internal stack, never on an app thread: PSRAM stacks abort.
- malloc under 16 KB lands in internal RAM (SPIRAM_MALLOC_ALWAYSINTERNAL), which is short: many small blocks
  (parsed JSON, lists) go to PSRAM explicitly. cJSON does (hooks in main.c: the Store's catalogue ran internal RAM
  out), and so does LVGL (CONFIG_LV_USE_CUSTOM_MALLOC, launcher/main/lv_mem_psram.c: the home screen at boot left
  145 KB internal free, now 215 KB; the Store open 58 KB, now 207 KB; no more fragmentation after it). A panic after a failed allocation logs it at the next boot ("before the panic", `papp_dev.py bootlog`). A brownout / watchdog
  reset logs at the next boot which start-up step the last boot was in and how many ms after its start (RTC breadcrumbs, main.c).
- Before the scheduler starts, a v1.x chip has only the internal RAM below 0x4ff3afc0 left after the static data (the rest
  holds the start-up stacks): constructors (esp_hosted's) and FreeRTOS's timer/idle tasks must fit there. esp_hosted's
  62 KB buffer pools are in PSRAM for that (2.x: CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM in each board's sdkconfig.board;
  3.x: CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM); without it 0.39.0 stopped at boot on
  the 7" v1.x (assert in vApplicationGetTimerTaskMemory). More static internal RAM (IRAM code, .bss) eats this margin.
- After temporarily editing and restoring a source file, touch it: an old timestamp keeps the stale object.
- `ESP_SYSTEM_PMP_IDRAM_SPLIT` stays off (FAST region needs executable heap SRAM). After copying an
  sdkconfig file back, touch it: an old timestamp makes the build silently keep the previous config.
- Commit/push only when asked.
