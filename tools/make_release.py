#!/usr/bin/env python3
"""
Prepares a launcher release for Settings -> Update: copies each board's built image
and writes latest.json next to them, then prints the gh command that publishes them.

    python tools/make_release.py [--out build/release]

Every board under boards/ (but the RETIRED ones) whose image is built at the current version goes in:
guition_p4_43 from launcher/build/launcher.bin, any other <id> from
launcher/build_<id>/launcher_<id>.bin (idf.py -B build_<id> -DLX_BOARD=<id> build).

Each board also gets launcher_<id>_full.bin: bootloader, partition table and launcher in one
file for a first install at address 0 (esptool or the ESP Tool web page).

Family images (docs/MULTI_BOARD_PLAN.md): a board listed in boards/<family>/members.txt gets a copy of
launcher/build_<family>/launcher_<family>.bin with its own project_name written in (tools/board_image.py),
when that image is built at the current version; otherwise its own build, as before. The family folders
themselves are not boards and get no entry.

Two update files: latest2.json (read first by launchers 0.48+: every board, every C6 offer, no size limit
but the launcher's 64 KB) and latest.json, the same shape for older launchers: only the boards in
OLD_LAUNCHER_BOARDS (a board that first ships with 0.48+ never runs a launcher that reads it), C6 offers
dropped as needed to stay under 4095 bytes. Both are built from the same entries.

latest.json lists each board under "boards"; its top-level fields are guition_p4_43's,
which is where launchers from before per-board releases look. "boards_big" lists them again for launchers
0.38+ on the 6.5 MB slots (components/lx_update/lx_update_net.c): only the boards whose entry differs from
"boards" (0.38+ fall back to "boards" per board).
Written compact and at most 4095 bytes: launchers up to 0.38 read no more of it. To save room:
- the update images have short names, lx_<short>.bin (SHORT below; the _full.bin keep the board id). The
  board only follows the "url", so the name is free;
- an entry whose "version" equals the top-level one leaves it out: every launcher since 0.21 then takes the
  top-level "version" (lx_update_net.c "if (!v) v = ... j ..."), before 0.21 only the top level was read.

Images over 3 MB: launchers before 0.38 (3 MB slots) can't install them, so such a board's "boards" entry
(and the top level) must name a bridge release, <= 3 MB and 0.38+, which moves the board to the bigger
slots; after that it reads "boards_big". Pass the bridge release's latest.json:
    gh release download v0.38.0 -R giltal/ESP32_P4_Launcher -p latest.json -O build/bridge_latest.json
    python tools/make_release.py --bridge build/bridge_latest.json The board reads
releases/latest/download/latest.json, so the newest published release (not a draft
or pre-release) is the one devices install.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_c6_fw  # noqa: E402  (c6_version: the C6 image a board gets)
import board_image  # noqa: E402  (a family image's copy for one board)
REPO = "giltal/ESP32_P4_Launcher"
FIRST = "guition_p4_43"
# Retired boards (docs/BOARD_SUPPORT.md) and their last release; later releases leave them out, and
# Settings > Update on them says there is no release for the board
RETIRED = {"waveshare_p4_rpi_dsi": "0.30.0"}
# Boards whose C6 keeps its maker's firmware: no C6 image offered by Settings > Update (ours is untested on them)
C6_MAKER_FW = {"waveshare_p4_35", "waveshare_p4_7b"}
# Boards with no Wi-Fi chip at all (BSP_CAP_NO_WIFI): never a C6 image for them
NO_C6 = {"olimex_p4_pc"}
# Over 4095 bytes, these boards' "c6" entries go, in this order: such a board's Wi-Fi chip firmware waits for
# a later release (or /sd/update/c6.bin); its launcher update is unaffected
C6_TRIM_ORDER = ["guition_p4_43_v3", "guition_p4_43", "waveshare_p4_35", "elecrow_p4_aio", "waveshare_p4_7b",
                 "guition_p4_7_v3", "guition_p4_7", "m5stack_tab5"]
# Boards that shipped with launchers which read only latest.json (up to 0.47): only these go into latest.json.
# Never add to it: a new board's launchers read latest2.json
OLD_LAUNCHER_BOARDS = {"guition_p4_43", "guition_p4_43_v3", "guition_p4_7", "guition_p4_7_v3", "m5stack_tab5",
                       "waveshare_p4_35", "waveshare_p4_7b", "elecrow_p4_aio", "waveshare_p4_rpi_dsi"}
# Launchers before 0.38 have 3 MB update slots (old partition table); 0.38+ moves a board to 6.5 MB slots
# on its first start (components/lx_update/lx_layout.c). A bigger image can't reach a board still on the
# old table, so for it "boards" names a bridge release (--bridge) and "boards_big" the image itself.
# Short names of the update images in the release (latest.json is limited to 4095 bytes, each url counts).
# A new board needs one here; the same short names as the BSP prefixes (bsp_board_rename.h)
SHORT = {"guition_p4_43": "g43", "guition_p4_43_v3": "g43v3", "guition_p4_7": "g7", "guition_p4_7_v3": "g7v3",
         "m5stack_tab5": "tab5", "waveshare_p4_7b": "w7b", "waveshare_p4_35": "w35", "elecrow_p4_aio": "eaio",
         "waveshare_p4_rpi_dsi": "wrpi", "olimex_p4_pc": "olx"}
OLD_SLOT = 0x300000
FIRST_BIG = "0.38.0"             # the first launcher that moves itself and reads "boards_big"


def vtuple(v):
    return tuple(int(x) for x in re.findall(r"\d+", v))


def image_of(board):
    """(the board's own build image, the name of its update image in the release)"""
    built = "launcher.bin" if board == FIRST else f"launcher_{board}.bin"
    folder = "build" if board == FIRST else f"build_{board}"
    if board not in SHORT:
        raise SystemExit(f"{board}: no short release name, add it to SHORT in tools/make_release.py")
    return os.path.join(ROOT, "launcher", folder, built), f"lx_{SHORT[board]}.bin"


def families():
    """board id -> family folder, from boards/<family>/members.txt"""
    out = {}
    for fam in sorted(os.listdir(os.path.join(ROOT, "boards"))):
        mf = os.path.join(ROOT, "boards", fam, "members.txt")
        if os.path.isfile(mf):
            for line in open(mf):
                line = line.strip()
                if line and not line.startswith("#"):
                    out[line] = fam
    return out


def merge_full(build_dir, app_name, app_path, out_path):
    """launcher_<id>_full.bin from a build's flash_args, with app_path in place of the build's app image"""
    lines = [l.split() for l in open(os.path.join(build_dir, "flash_args")) if l.strip()]
    args = []
    for l in lines:
        if len(l) == 2 and l[0].startswith("0x"):
            f = app_path if os.path.basename(l[1]) == app_name else os.path.join(build_dir, l[1])
            args += [l[0], os.path.abspath(f)]
        else:
            args += l
    subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32p4", "merge_bin", "-o",
                    os.path.abspath(out_path)] + args, cwd=build_dir, check=True, stdout=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "release"))
    ap.add_argument("--bridge", metavar="LATEST_JSON",
                    help="latest.json of a release <= 3 MB, 0.38+: what boards on the old 3 MB slots get "
                         "when this release's image is bigger")
    args = ap.parse_args()

    header = open(os.path.join(ROOT, "components", "lx_common", "include", "lx_common.h")).read()
    version = re.search(r'LX_LAUNCHER_VERSION\s+"([^"]+)"', header).group(1)
    tag = f"v{version}"
    os.makedirs(args.out, exist_ok=True)

    bridge = None
    if args.bridge:
        bridge = json.load(open(args.bridge))
        if vtuple(bridge["version"]) < vtuple(FIRST_BIG):
            raise SystemExit(f"--bridge: {bridge['version']} is older than {FIRST_BIG}, it can't move a board")
    boards, big, files = {}, {}, []
    fam_of = families()
    for board in sorted(os.listdir(os.path.join(ROOT, "boards"))):
        if not os.path.isfile(os.path.join(ROOT, "boards", board, "sdkconfig.board")):
            continue
        if os.path.isfile(os.path.join(ROOT, "boards", board, "members.txt")):
            continue                                    # a family: its members get the entries
        if board in RETIRED and vtuple(version) > vtuple(RETIRED[board]):
            print(f"skip {board}: retired after {RETIRED[board]}")
            continue
        path, name = image_of(board)
        full = f"launcher_{board}_full.bin"
        fam = fam_of.get(board)
        fpath = os.path.join(ROOT, "launcher", f"build_{fam}", f"launcher_{fam}.bin") if fam else ""
        fdata = open(fpath, "rb").read() if fpath and os.path.isfile(fpath) else b""
        if fam and version.encode() in fdata:
            # this board's copy of its family's image: its project_name names it (bsp_dispatch picks by it)
            data = board_image.patch(fdata, board)
            board_image.check(data)
            with open(os.path.join(args.out, name), "wb") as f:
                f.write(data)
            merge_full(os.path.dirname(fpath), os.path.basename(fpath), os.path.join(args.out, name),
                       os.path.join(args.out, full))
            print(f"{board}: from the {fam} image")
        else:
            if fam:
                print(f"note: {board}: {os.path.relpath(fpath, ROOT)} not built at {version}, using its own build")
            if not os.path.isfile(path):
                print(f"skip {board}: {os.path.relpath(path, ROOT)} not built")
                continue
            data = open(path, "rb").read()
            if version.encode() not in data:
                print(f"skip {board}: image is not version {version}, rebuild it")
                continue
            shutil.copyfile(path, os.path.join(args.out, name))
            # flash_args = the build's own addresses and files (bootloader, partition table, otadata, app)
            subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32p4", "merge_bin",
                            "-o", os.path.abspath(os.path.join(args.out, full)), "@flash_args"],
                           cwd=os.path.dirname(path), check=True, stdout=subprocess.DEVNULL)
        files.append(name)
        files.append(full)
        boards[board] = {
            "version": version,
            "url": f"https://github.com/{REPO}/releases/download/{tag}/{name}",
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        }
        # Wi-Fi chip firmware matching this board's esp_hosted (tools/build_c6_fw.py), offered by Settings > Update
        # (a 3.x launcher keeps the 2.12 C6 firmware: build_c6_fw.c6_hosted_version)
        hosted = build_c6_fw.c6_hosted_version(board)
        c6_ver = build_c6_fw.c6_version(hosted) if hosted else ""
        c6 = os.path.join(ROOT, "build", "c6_fw", f"c6_{c6_ver}.bin") if hosted else ""
        # build_c6_fw.py builds the SDIO image; a board wired over SPI would lose its Wi-Fi chip to it
        cfg = open(os.path.join(ROOT, "boards", board, "sdkconfig.board")).read()
        spi = ("CONFIG_ESP_HOSTED_SPI_HOST_INTERFACE=y" in cfg               # esp_hosted 2.x name
               or "CONFIG_ESP_HOSTED_HOST_TRANSPORT_BUS_SPI=y" in cfg)       # 3.x
        if board in NO_C6:
            pass                                    # no Wi-Fi chip on the board
        elif spi:
            print(f"note: {board}: C6 over SPI, no C6 firmware in the release for it")
        elif board in C6_MAKER_FW:
            print(f"note: {board}: its C6 keeps the maker's firmware, none in the release for it")
        elif c6 and os.path.isfile(c6):
            c6_name = os.path.basename(c6)
            if c6_name not in files:
                shutil.copyfile(c6, os.path.join(args.out, c6_name))
                files.append(c6_name)
            c6_data = open(c6, "rb").read()
            boards[board]["c6"] = {
                "version": c6_ver,
                "url": f"https://github.com/{REPO}/releases/download/{tag}/{c6_name}",
                "size": len(c6_data),
                "sha256": hashlib.sha256(c6_data).hexdigest(),
            }
        elif hosted and hosted.startswith("2."):
            print(f"note: {board}: no {os.path.relpath(c6, ROOT)} (python tools/build_c6_fw.py --board {board})")
    if not boards:
        raise SystemExit("no board image built at this version")
    # 0.38+ on the big slots: this release. Boards still on the 3 MB slots: this release if it fits, else the bridge
    big = {b: dict(e) for b, e in boards.items()}
    for board, e in list(boards.items()):
        if e["size"] <= OLD_SLOT:
            continue
        old = (bridge or {}).get("boards", {}).get(board)
        if bridge and not old:
            # Not in the bridge release (0.38+): the board first shipped after it, so every unit of it already
            # runs on the big slots (waveshare_p4_7b, 0.45.0). Its "boards" entry can be the image itself.
            print(f"{board}: {e['size']:#x} > 3 MB, not in the bridge {bridge['version']}: shipped later, no old layout")
            continue
        if not old or old.get("size", OLD_SLOT + 1) > OLD_SLOT:
            raise SystemExit(f"{board}: image {e['size']:#x} > {OLD_SLOT:#x}: boards still on the old 3 MB slots "
                             f"need a bridge release (--bridge <its latest.json> with a <= 3 MB {board} image)")
        # Without its c6 entry: only launchers before 0.38 read it, they install the bridge first and then read
        # "boards_big", which offers the Wi-Fi chip firmware. Each c6 entry is ~215 bytes, and with four boards
        # behind the bridge (0.39.2) the file was 4738 bytes, over the 4095 those launchers read
        boards[board] = {k: v for k, v in old.items() if k != "c6"}
        boards[board]["version"] = old.get("version", bridge["version"])
        print(f"{board}: {e['size']:#x} > 3 MB, old-layout boards get the bridge {boards[board]['version']}")
    if FIRST not in boards:
        print(f"warning: no {FIRST} image; launchers older than per-board releases will see no update")

    # The top level without "c6": only launchers before per-board entries (0.21) read it, and "c6" came in 0.28
    top = {k: v for k, v in boards.get(FIRST, {}).items() if k != "c6"}
    manifest = {"version": version, **top, "boards": boards}
    # 0.38+ take a board's "boards_big" entry when there is one, else its "boards" entry: only the boards
    # whose entries differ (the ones behind a bridge) go in, which keeps the file under 4 KB
    big = {b: e for b, e in big.items() if boards.get(b) != e}
    if big:
        manifest["boards_big"] = big
    if FIRST in boards:
        manifest["version"] = boards[FIRST]["version"]       # what launchers before per-board releases compare
    # An entry's "version" equal to the top level's is left out: launchers since 0.21 fall back to the top level
    # (behind a bridge that is the bridge's version, in every "boards" entry pointing at it)
    for part in ("boards", "boards_big"):
        for e in manifest.get(part, {}).values():
            if e.get("version") == manifest["version"]:
                del e["version"]
    # latest2.json: everything (launchers 0.48+ read up to 64 KB of it)
    text2 = json.dumps(manifest, separators=(",", ":"))
    if len(text2) > 60 * 1024:
        raise SystemExit(f"latest2.json is {len(text2)} bytes: launchers read 64 KB")
    with open(os.path.join(args.out, "latest2.json"), "w") as f:
        f.write(text2)
    print(f"latest2.json: {len(text2)} bytes")
    files.append("latest2.json")
    # latest.json: launchers up to 0.38 read at most 4096 bytes of it: a longer file is cut and the board says
    # "The release information is not valid." Only the boards they can run, C6 offers dropped to fit
    manifest = json.loads(text2)
    for part in ("boards", "boards_big"):
        for b in [b for b in manifest.get(part, {}) if b not in OLD_LAUNCHER_BOARDS]:
            del manifest[part][b]
    text = json.dumps(manifest, separators=(",", ":"))
    for board in C6_TRIM_ORDER:
        if len(text) <= 4095:
            break
        for part in ("boards", "boards_big"):           # a board behind the bridge has its c6 in "boards_big"
            if "c6" in manifest.get(part, {}).get(board, {}):
                del manifest[part][board]["c6"]
                text = json.dumps(manifest, separators=(",", ":"))
                print(f"note: {board}: no C6 offer in latest.json (over 4095 bytes with it); latest2.json has it")
    if len(text) > 4095:
        print(json.dumps(manifest, indent=1))
        raise SystemExit(f"latest.json is {len(text)} bytes: launchers up to 0.38 read only 4095")
    with open(os.path.join(args.out, "latest.json"), "w") as f:
        f.write(text)
    print(f"latest.json: {len(text)} bytes (launchers up to 0.38 read 4095)")
    files.append("latest.json")
    print(json.dumps(manifest, indent=2))
    assets = " ".join(f'"{args.out}/{n}"' for n in files)
    print(f"\ngh release create {tag} -R {REPO} --title \"Launcher {version}\" {assets}")


if __name__ == "__main__":
    main()
