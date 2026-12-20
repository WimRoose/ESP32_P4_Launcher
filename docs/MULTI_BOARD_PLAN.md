# One launcher image per chip family

Status: plan (2026-12-16), nothing built yet.

## Why

Every board in `boards/` is its own build: its own `sdkconfig.board`, its own image, its own entry in a release.
0.47.1 built 8 boards in about 45 minutes, and the 10" boards (one v1.x chip, one v3.x) make 10. Each new board
adds another build to every release, and a change to the core is only really checked on the boards we test.

Goal: build the launcher **once per chip family** and choose the board's code when the launcher starts. A new
board then adds a board module and a line in a table, not a build.

## What has to stay a build choice

Two things are fixed when the image is built:

- **Chip generation.** IDF 5.5 builds either for v0.x/v1.x (`ESP32P4_SELECTS_REV_LESS_V3=y`, max rev 1.99) or for
  v3.x (`=n`, min rev 3.0, max 3.99). The two are not compatible, and the bootloader refuses the wrong one. The
  Waveshare 3.5"'s `CONFIG_ESP32P4_REV_MIN_1` is ignored: its `sdkconfig` resolves to min rev 3.0.
- **How the C6 is connected.** esp_hosted picks SDIO or SPI at build time (`H_TRANSPORT_IN_USE`).

So the families are:

| Family | Boards today | Coming |
|---|---|---|
| `p4v1_sdio` | guition_p4_43, guition_p4_7, m5stack_tab5, waveshare_p4_7b | 10" v1 |
| `p4v3_sdio` | guition_p4_43_v3, guition_p4_7_v3, waveshare_p4_35 | 10" v3 |
| `p4v1_spi` | elecrow_p4_aio | |

That is 3 builds for 10 boards. `waveshare_p4_rpi_dsi` is retired.

## What differs inside a family today

Diffing the `sdkconfig.board` files of each family leaves only these (everything else is shared):

| Difference | Today | In a family image |
|---|---|---|
| C6 SDIO pins, reset GPIO, clock (10 / 40 MHz), bus width, queue sizes | Kconfig | esp_hosted 3.x has `eh_host_sdio_set_config()` (pins, reset, clock, width, queues) before init. Turn off `CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN`, and have the board module set the config and start esp_hosted |
| Wi-Fi transmit cap (Tab5: 13 dBm) | `CONFIG_LX_WIFI_MAX_TX_QDBM` | a field in the board table, used by `lx_net.c` |
| Brownout level (level 5 on the 7" and 7B) | Kconfig | build with the most permissive level of the family and set the board's level at start-up, or one shared level once tested |
| Camera sensor (OV02C10 7", SC202CS Tab5) and the camera stack | Kconfig + `extra_components.txt` | both sensors and the stack in every image of the family; the board module says which (or none) |
| Bluetooth (Bluedroid on all but the Waveshare 3.5") | Kconfig | Bluedroid in the whole family; a board without BT over its C6 says so (`BSP_CAP_*`), the code is unused |
| CPU 360 MHz on the Waveshare 3.5" (the other v3 boards run 400) | Kconfig | the family default; the board lowers its own clock at start-up if it needs to |
| `ESP32P4_TAB5_C6_BOARD`, `ESP_HOSTED_P4_DEV_BOARD_FUNC_BOARD` | Kconfig | they only set esp_hosted's pin defaults: replaced by the run-time config above |
| The BSP itself (`boards/<id>/board/*.c`) | one component per build | all boards of the family linked in, picked at start-up (below) |

The core is already clean: apart from Bluetooth (`LX_BT_BLUEDROID`) and the Tab5's transmit cap, nothing in
`components/` or `launcher/main` tests the board at build time. It only talks to hardware through `bsp.h`
(about 50 functions plus `bsp_info()`). The v3 boards already reuse the v1 sources (`guition_p4_7_v3` has
only a `CMakeLists.txt`), and the 7" already finds its panel at run time.

## How the launcher knows its board

No guessing by driving pins: on the wrong board an output could fight another chip's output.

**Proposed: the board id is in the image's app descriptor.** `esp_app_desc_t.project_name` already names the
board (`launcher_m5stack_tab5`; `launcher` = the 4.3" v1), and the update check (`lx_update.c image_ok_at`)
compares it. The family is built once; `tools/make_release.py` then writes one copy per board, with
that board's `project_name` patched in and the image checksum and appended SHA-256 recomputed. At start-up the
launcher reads `esp_app_get_description()->project_name` and selects that board's module.

Why this way:
- Nothing changes on the flash layout: no new partition, no NVS key to lose.
- Old launchers update as they do today: Settings → Update and the SD card both still find an image whose
  name matches theirs, so no bridge release is needed for the name.
- A full image and an update for the same board carry the same id; the board can't be "re-identified" by mistake.
- It costs one file per board in the release, but those are copies, not builds (about 3.3 MB each).

Fallback for a developer's own build (no patched copy): `-DLX_BOARD=<id>` still sets the name, as today.
Read-only probing (for example reading the touch controller's ID over I2C) can confirm the id and log a
warning, but never choose the pins.

## BSP dispatch

Each `boards/<id>/board` becomes a module that fills a table instead of defining the `bsp_*` functions:

```c
typedef struct {
    bsp_info_t info;                 /* id, name, caps, display size and rotation */
    esp_err_t (*init)(void);
    esp_err_t (*display_init)(void);
    /* ... one entry per bsp.h function ... */
    const lx_board_net_t *net;       /* C6 SDIO pins/reset/clock, TX cap */
} bsp_board_t;
```

`components/bsp` keeps the `bsp_*` functions the core calls and forwards to the selected table. A missing
entry gets today's weak default (`ESP_ERR_NOT_SUPPORTED`, -1, false). Each board's files make their own
symbols `static` or prefix them, so two boards link side by side.

Cost, measured on the 0.47.1 builds (`esp_idf_size --archives`):

| Board module | static internal RAM | flash |
|---|---|---|
| guition_p4_43 | 0.4 KB | 9 KB |
| guition_p4_7 | 1.8 KB | 10 KB |
| m5stack_tab5 | 1.9 KB | 25 KB |
| waveshare_p4_7b | 0.2 KB | 5 KB |
| camera stack (esp_video + lx_camdrv) | 1.3 KB | 47 KB |

About 5-6 KB of static internal RAM for the whole v1 family. That matters: before the scheduler starts, a
v1.x chip has only the RAM below 0x4ff3afc0 left (see CLAUDE.md), and 0.39.0 already stopped at boot once
when that margin ran out. Rule for the modules: large buffers and tables are allocated at init by the board
that runs (PSRAM where possible), not static; only the selected board's init runs. Check `free_internal`
and the timer-task assert on the 7" v1 with every board linked in.

Image size: about 3.3-3.4 MB with every module and the camera stack, in the 6.5 MB slots. Boards still on the
pre-0.38 table (3 MB slots) go through the existing bridge (`make_release --bridge`), as now.

## Release and update flow

- `make_release.py` builds (or takes) the 3 family images, then writes `lx_<short>.bin` (short names keep latest.json small) and
  `launcher_<id>_full.bin` per board from them (patched name, same bootloader and partition table as now).
- `latest.json` keeps one entry per board id in `boards` / `boards_big` (the online update looks up
  `bsp_info()->id`), each pointing at that board's copy. Launchers back to 0.38 understand it unchanged.
- Release testing: one board per family in depth (7" v1, 7" v3, and whoever has an Elecrow), plus a boot check
  on every board we have. Today every image is a separate build, so a board we don't test runs an image nobody started.

## Migration order

1. **esp_hosted at run time** (no board merge yet): turn off the auto-init, have each board module call
   `eh_host_sdio_set_config()` and start esp_hosted from `bsp_init` / `lx_net`. Remove the pin options from
   `sdkconfig.board`. Test on the 7" v1, 7" v3 and Tab5: same Wi-Fi speed, C6 update still works.
   *Done 2026-12-16:* `bsp_c6_sdio()` (bsp.h) on the five SDIO boards, `lx_net_hosted_start()` right after
   `bsp_init`, `CONFIG_ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN=n`. Tested on the 7" v1, 7" v3 and the Tab5:
   esp_hosted logs the board's pins, Wi-Fi / DNS / TLS, a BLE scan over the C6 and the smoke tests pass, internal
   RAM unchanged (7" v1: 305 KB free after boot); a C6 update (2.12.13-lx1 reinstalled on the Tab5) completes
   and the C6 comes back. The Elecrow (SPI) builds. The pins stay in
   `sdkconfig.board` too (same values) until the first family image: removing them means esp_hosted's
   defaults (GPIO 14-19, 54) in the build, which are free header pins on the Tab5 and should only be dropped
   once nothing can use them before the board's config is set.
2. **The other Kconfig differences** become board-table fields (TX cap, brownout, camera, BT caps).
   *Done 2026-12-16 (except BT):* `bsp_wifi_max_tx_qdbm()` (Tab5 52 = 13 dBm, logged once at the first radio
   start; `CONFIG_LX_WIFI_MAX_TX_QDBM` and lx_net's Kconfig removed) and `bsp_brownout_level()` (5 on the 7",
   7B, Elecrow; 7 elsewhere), applied by main.c right after `bsp_init` with `brownout_ll_set_threshold` over
   the build's level (still the same per build, so the log says "brownout level 5 (build 5)"). Camera: the
   7" and Tab5 builds have both sensor drivers (OV02C10 + SC202CS, ~50 KB on the 7" image, 11 KB on the Tab5);
   esp_video tries each and keeps the one whose ID answers: the Tab5 found its SC202CS (12 fps in the Camera
   app), the 7" v3 its OV02C10 (1288x728, 30 fps). Tested on the 7" v1, 7" v3, Tab5: boot logs, smoke, Wi-Fi.
   BT needs no field: every v1.x board builds Bluedroid already; in the v3.x family the Waveshare 3.5" builds
   no Bluetooth, so the family image takes Bluedroid and that board's BLE slot stays NULL (a step 4/5 check).
   Found on the way, both in 0.47.1 too: (a) `CONFIG_VFS_MAX_COUNT` 8 ran out with a USB drive mounted, so
   the 7" Camera app said "no camera" (esp_video could not register video0); 16 now, in sdkconfig.defaults.
   (b) After a C6 update the restart panics in task `sdio_write` (illegal instruction, `panic_abort`) on the
   Tab5, 0.47.1 as well: the update completes, but a crash record is left. Fixed on main-next (lx_c6.c drops
   esp_wifi_remote's esp_wifi_stop shutdown handler before the restart: its RPC hit the restarted C6).
3. **Dispatch**: `bsp_board_t`, the forwarding layer in `components/bsp`, boards converted one by one.
   Still built per board, so nothing changes for users.
   *Done 2026-12-16:* `bsp_fns.h` lists the 43 board functions of bsp.h once (camera excluded: lx_camdrv
   implements it). `bsp_board.h` = the table; `bsp_dispatch.c` = the real bsp_* functions, forwarding or giving
   the old weak defaults (bsp_optional.c and the weak copies in lx_devlink / lx_input / lx_svc_irq / lx_svc_pwr
   are gone). Boards did not change their sources: their CMakeLists forces `bsp_board_rename.h` in with a
   prefix (g43_, g7_, tab5_, w7b_, w35_, eaio_, wrpi_, olx_) and adds `components/bsp/board/bsp_board_table.c`,
   which fills the table from weak references and registers it from a constructor. The board is picked at
   the first bsp_* call: the image's project_name ("launcher_<id>", "launcher" = guition_p4_43), else the only
   one. Cost: 2.5 KB of flash, no internal RAM. All 8 boards build; 7" v1, 7" v3, Tab5 boot on it
   ("bsp: board ... 1 board linked"), smoke, Wi-Fi, Tab5 battery + camera, 7" v3 camera pass.
4. **First family image**: `guition_p4_7` + `m5stack_tab5` in one `p4v1_sdio` build, id from the patched
   name. Test both boards from one build.
   *Done 2026-12-16:* `idf.py -B build_p4v1_sdio -DLX_BOARD=p4v1_sdio build`. `boards/p4v1_sdio` has
   `members.txt` (guition_p4_7, m5stack_tab5), the family's `sdkconfig.board` (the 7"'s: its esp_hosted pins and
   10 MHz are only defaults now, brownout 5 = the lowest member's) and `extra_components.txt`; its `board`
   component only requires the members. IDF names a component after its folder (every board's is "board"), so
   launcher/CMakeLists.txt makes `build/.../lx_members/board_<id>`: a CMakeLists.txt that includes the board's
   own (its paths are now `${LX_BOARD_SRC_DIR}/...`) and a copy of its idf_component.yml with override_path made
   absolute. Nothing of a board is copied into the repository. Name clashes between boards were three:
   `board_i2c_bus`, `board_set_cap`, `lx_camdrv_board_cfg`, now prefixed by bsp_board_rename.h; lx_camdrv takes
   the board's camera settings from the table (`bsp_board_camera_cfg`). `tools/board_image.py IMAGE BOARD OUT`
   writes the board's project_name into a copy (checksum and SHA-256 recomputed; esptool image_info: valid).
   Result: 3.39 MB (+37 KB over the 7" alone), static internal RAM +3.4 KB. Flashed the copies at ota_0:
   7" v1 picks guition_p4_7 ("2 boards linked"), 298 KB internal free after boot (its own image: 301 KB), C6 on
   its pins at 10 MHz; Tab5 picks m5stack_tab5, brownout 7 over the build's 5, C6 at 40 MHz on its pins, Wi-Fi cap,
   296 KB free. Both: home screen, Wi-Fi + DNS + TLS, BLE scan over the C6, smoke tests; Tab5 camera (12 fps) and
   battery. Not done: Ethernet and the "New Panel" detection on the 7" (no such unit here), the image's own
   name ("launcher_p4v1_sdio") is refused by the SD / online update check, as it should be.
5. **All families**, `make_release.py` packing, then the 10" boards join as modules.
   *Done 2026-12-16 (but the 10" boards and two members):* `p4v1_sdio` = guition_p4_7, m5stack_tab5,
   guition_p4_43, waveshare_p4_7b (no other names clash; 3.40 MB, static internal RAM 166.6 KB); `p4v3_sdio` =
   guition_p4_7_v3, guition_p4_43_v3 (3.37 MB; its sdkconfig.board = the 7" v3's settings exactly; the 3.5"
   joined later, below). Left out: the Elecrow (SPI C6, its own build as before). `make_release.py`: a board listed in a family's members.txt gets the family image with its own
   project_name (board_image.patch), and its `_full.bin` is the family build's bootloader / partition table with
   that copy as the app (merge_full); a family not built at this version falls back to the board's own build.
   A board not in the bridge release (0.38.0) is shipped after it, so it never had the 3 MB slots: its "boards"
   entry is the image itself (waveshare_p4_7b). C6 trimming now also looks in "boards_big".
   Tested from build/s5_release (make_release's copies): 7" v1, 7" v3, Tab5 at ota_0, each picks its board
   ("4 boards linked" / "2 boards linked"), C6 on its own pins, brownout as before, smoke + Wi-Fi pass, 7" v3
   camera; 7" v1 297 KB internal free, Tab5 295 KB, 7" v3 268 KB (as its own image). SD update: a copy given
   another version installs on the 7" v1 the way users update (box, Install, restart on ota_1, "confirmed").
   latest.json: every image of a family is now over 3 MB, so the 4.3" (v1, v3) also go behind the bridge, and
   the file came to 4143 bytes (over the 4095 launchers up to 0.38 read) even without the 4.3" C6 offers. Now
   3911: the update images are called `lx_<short>.bin` (make_release.py SHORT; README lists them), and an entry
   whose "version" equals the top level's leaves it out (launchers since 0.21 fall back to the top level, which
   behind the bridge is the bridge's version; checked on the 7" v1 with a test file: entry without a version,
   top level 0.47.8 -> "update check: 0.47.8"). The 4.3" C6 offers still go (with either one it is ~35 bytes
   over); /sd/update/c6.bin still works for them. A board shipped after 0.38 adds ~220 bytes (~430 with a C6
   offer): the 10" boards will need more C6 offers dropped, or online updates for launchers <= 0.38 ended.
   The Waveshare 3.5" joined `p4v3_sdio` the same day: it runs the family's 400 MHz (its own build: 360, from
   the original port, no reason recorded; 400 is the v3.x default the other v3 boards run) and has Bluedroid
   built in; `BSP_CAP_C6_NO_BT` (bsp.h) keeps lx_bt off its C6, which runs Waveshare's 1.4 firmware, never
   tried with Bluetooth, so Bluetooth works only with a USB dongle. Its brownout level (7), C6 clock (40 MHz)
   and queues (20) come from the board at run time. Cost: the family's static internal RAM +11 KB (its SPI
   display driver's IRAM code); on the 7" v3 258 KB free after boot (268 KB before). Tested on the 7" v3
   only ("3 boards linked", smoke, Wi-Fi, BLE scan over the C6, camera); no 3.5" here. latest.json: the 3.5"'s
   own image fit the 3 MB slots, the family's doesn't, so it goes behind the bridge too: 4129 bytes, over again.
   Solved with two files: launchers 0.48+ read `latest2.json` first (every board, every C6 offer, up to 64 KB),
   `latest.json` only when a release has none; it keeps the boards of launchers up to 0.47 and drops C6 offers
   to fit (now 3910 bytes, latest2.json 4567). A board new since 0.48 is only in latest2.json, so the 10"
   boards cost latest.json nothing. Tested on the 7" v1, 7" v3, Tab5 with a local server: latest2.json read
   (C6 offer included, also the 7" v3's that latest.json drops); without latest2.json the fallback reads
   latest.json; server out of reach = one error, no second try; against the real 0.47.1 release (no
   latest2.json yet) all three fall back and say "latest".
   The 10" boards: a `boards/<id>/board` like the others (prefix in its CMakeLists, `LX_BOARD_SRC_DIR` paths,
   `bsp_c6_sdio`, `bsp_wifi_max_tx_qdbm`, `bsp_brownout_level`), its id added to the family's members.txt;
   a single-board build of it works as before for bring-up. Its sdkconfig.board must not need anything the
   family's lacks (diff them); a new name shared by two boards' sources goes into bsp_board_rename.h.

Each step is a normal release on its own, so nothing has to land at once.

## Open questions

- Brownout: one level for the family, or set at start-up (IDF sets it from Kconfig during start-up).
- The 4.3"'s image is called `launcher` (no board in the name); its id needs a special case, as `lx_update_net.c` already has.
- Whether the Elecrow's SPI C6 is worth its own family or stays a per-board build.
- `managed_components/` is shared between builds today (esp_hosted differed per board); with 3 families on
  one esp_hosted version this goes away.

## Considered and set aside: a base image plus a loaded "upper" part

Building the drivers once as a base and loading the launcher itself (home, Store, services) as a module, the
way apps are loaded, would make updates small. But the upper part calls IDF, FreeRTOS, LVGL, lwIP and Bluedroid
directly: thousands of functions whose structures depend on `sdkconfig`. The base would have to export all of
them as a frozen interface, and every IDF update would break it. The family image gets the build saving with
ordinary static linking.
