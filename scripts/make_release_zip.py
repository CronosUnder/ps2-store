#!/usr/bin/env python3
"""Package an ActionSTORE PS2 release zip for GitHub releases.

    python scripts/make_release_zip.py

Reads the version from native/package.json and writes
dist/ActionStorePS2-PPSA99421-v<version>.zip with the PPSA99421/ title tree
(what the console-side self-updater downloads and unpacks) plus INSTALL.txt.
"""
from __future__ import annotations

import json
import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "native")
PKG = os.path.join(NATIVE, "package", "PPSA99421")
DIST = os.path.join(ROOT, "dist")

# Third-party extras (elfldr) live in native/extras (tracked) and ship inside
# the package as PPSA99421/extras/ so the autoloader can point at a stable path
# and self-updates carry them along.
FILES = [
    "PPSA99421/catalog.jsonl",
    "PPSA99421/eboot.bin",
    "PPSA99421/ps2d.elf",
    "PPSA99421/updater.elf",
    "PPSA99421/sce_module/libc.prx",
    "PPSA99421/sce_sys/icon0.png",
    "PPSA99421/sce_sys/param.json",
    "extras/elfldr-ps5.elf",
    "extras/LICENSE-elfldr.txt",
    "extras/README.txt",
]


INSTALL_TXT = """ActionSTORE PS2 {ver} (PPSA99421)
=====================================

Requirements (jailbroken PS5, no HEN needed)
  1. kstuff        - runs fake-signed apps (the store itself). On firmware
                     14.00-14.42 use kstuff-ng 1.06 or newer.
  2. ShadowMountPlus - mounts /data/homebrew apps and the PS5SX2 emulator.
  3. PS5SX2 (PPSA99203) installed - the games land in its games folder
     /data/PCSX2/games (external drive: <drive>/PCSX2/games).
  4. An ELF loader listening on port 9021:
     - Firmware 13.60 and below: add the bundled elfldr to your autoloader.
       It is in this zip at PPSA99421/extras/elfldr-ps5.elf
       (ps5-payload-dev/elfldr v0.28, GPL-3.0, rebuilt with 14.00-14.42
       support). Example autoload.txt:

           kstuff.elf
           shadowmountplus.elf
           !3000
           elfldr-ps5.elf

       Put elfldr last and keep the short delay: starting it replaces the
       loader that is already running (Payload Manager's own one, for
       example).
     - Firmware 14.00-14.42 (ElNino): the jailbreak already starts its own
       ELF loader on port 9021 when the chain finishes. Do NOT add the
       bundled elfldr on top of it - ElNino's loader is the one for 14.xx
       and the store just uses it. Re-run the ElNino chain and open the tile.
     The store cannot start the loader itself - an app runs in its sandbox,
     elfldr lives in a payload process - so the loader has to come from the
     boot chain (13.60 and below) or from the jailbreak (14.00-14.42).

Install (first time)
  1. Copy the PPSA99421 folder from this zip to /data/homebrew/PPSA99421
     on the PS5 (FTP port 2121 or ps5upload). Keep sce_module/, sce_sys/,
     extras/ and catalog.jsonl (catalog.jsonl must sit next to eboot.bin).
  2. Firmware 13.60 and below: add
     /data/homebrew/PPSA99421/extras/elfldr-ps5.elf to your autoload list
     next to kstuff and ShadowMountPlus (see Requirements).
     Firmware 14.00-14.42: nothing to add - ElNino already runs a loader
     on 9021.
  3. Let ShadowMountPlus scan /data/homebrew (or POST :10101/api/v1/scan).
  4. Re-run the jailbreak (or reboot and jailbreak again), then open the
     ActionSTORE PS2 tile on the home screen.

Update
  The store updates itself: when a newer GitHub release is published on
  DoctorXGR/ps2-store it shows a Software Update prompt (X = download &
  install, O = later), downloads the release zip, stages it and swaps the
  package in place. When the update is installed the app closes and a PS5
  notification tells you it is done - open ActionSTORE PS2 again to start
  the new version. The updater does not relaunch the app by itself.
  Manual update: copy the PPSA99421 folder over /data/homebrew/PPSA99421
  and restart the tile.

If the store says "no ELF loader on port 9021"
  Nothing is listening on 9021. Firmware 13.60 and below: check that
  elfldr-ps5.elf is in your autoload list and that the console was
  restarted through the exploit since you added it. Firmware 14.00-14.42:
  re-run the ElNino chain (it starts the loader when it finishes).
  Run just kstuff + ShadowMountPlus + one loader - nothing else is required.

"Me pide ps2d.elf, lo lanzo y no hace nada"
  ps2d.elf is a background service, not an app. Launching it by hand from
  an ELF loader / file manager opens no window and shows nothing - that is
  normal. Do NOT run it manually: open the ActionSTORE PS2 tile on the home
  screen and it starts ps2d.elf by itself. If the tile is missing, ShadowMountPlus
  has not scanned /data/homebrew/PPSA99421 yet (step 3 above), or the folder
  is incomplete (catalog.jsonl must be next to eboot.bin).

If the store stays on "Starting the store service" and the log says
"service unreachable" / "service start: ps2d.elf sent to the console loader"
  The screen shows the reason after 10 s. "ps2d.elf was accepted by the
  ELF loader but the service did not answer" means the loader took the payload
  but it did not run - reinstall this zip (built with the 14.00-14.42 capable
  payload SDK) and re-run the jailbreak chain. "no ELF loader" means no loader
  is listening on 9021 (see the section above).

What is in the zip
  PPSA99421/eboot.bin              the store UI (SDL app)
  PPSA99421/ps2d.elf               the console service (:34283), firmware 1.00-14.42
  PPSA99421/updater.elf            the self-update payload
  PPSA99421/catalog.jsonl          PS2 catalogue (one title per game, all regional and disc versions inside)
  PPSA99421/sce_module/libc.prx    runtime
  PPSA99421/sce_sys/               title metadata + icon
  PPSA99421/extras/elfldr-ps5.elf  ELF loader v0.28 rebuilt for 14.00-14.42 (port 9021), GPL-3.0, bundled
  PPSA99421/extras/LICENSE-elfldr.txt, README.txt
"""


def main() -> int:
    pkgjson = json.load(open(os.path.join(NATIVE, "package.json"), encoding="utf-8"))
    ver = pkgjson["version"]
    os.makedirs(DIST, exist_ok=True)
    out = os.path.join(DIST, f"ActionStorePS2-PPSA99421-v{ver}.zip")
    install = INSTALL_TXT.format(ver=ver)
    with open(os.path.join(DIST, "INSTALL.txt"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write(install)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for arc in FILES:
            if arc.startswith("extras/"):
                src = os.path.join(NATIVE, *arc.split("/"))
                out_arc = "PPSA99421/" + arc
            else:
                src = os.path.join(NATIVE, "package", *arc.split("/"))
                out_arc = arc
            if not os.path.exists(src):
                raise SystemExit(f"missing {src}")
            z.write(src, out_arc)
        z.writestr("INSTALL.txt", install)
    print("wrote", out, os.path.getsize(out), "bytes")
    with zipfile.ZipFile(out) as z:
        for i in z.infolist():
            print(" ", i.filename, i.file_size)
    return 0


if __name__ == "__main__":
    sys.exit(main())
