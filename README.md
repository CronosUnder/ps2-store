<p align="center">
  <img src="native/assets/ActionSTORE-PS2.png" width="420" alt="ActionSTORE PS2">
</p>

<h1 align="center">ActionSTORE PS2</h1>

<p align="center">A PS2 game store for your PS5.</p>

---

ActionSTORE PS2 is a PS5 homebrew app that lets you browse PS2 games, pick a regional / disc
version and drop it straight into the PS5SX2 emulator — cover art, genres and search
included. Press X and it pulls the game's archive from the source, extracts the disc image,
puts it in the emulator's games folder, and the game shows up on the PS5SX2 shelf on the
next start.

## Features

- PS2 game catalogue with cover art and search (Triangle) — a dense 8 x 3 poster wall (24 games per screen) with a cached background and 4 parallel cover fetchers
- Genre categories (Action, Adventure, Shooter, RPG, Strategy, Puzzle, Platform, Racing, Sports, Simulator, Arcade, Music, Casual), stepped with L2 / R2
- Top bar tabs (STORE, IN PS5SX2, DOWNLOADS), switched with L1 / R1
- Original lo-fi soundtrack with a `MUSIC ON / MUSIC OFF` pill (top right); **R3** toggles it and the state is saved
- One card per game, all regional and multi-disc versions inside (US / EU / JP / Asia / Korea / Australia + Disc 1..N)
- Disc-image titles from third-party hosts (vimm.net PS2 Vault, romspedia): the archive (7z / zip / rar) downloads, extracts safely into the PS5SX2 games folder as an `.iso` / `.bin` / `.img` / `.chd` / `.cso` / `.zso`, and the archive is deleted afterwards (unsafe paths inside an archive are refused)
- PlayStation Store PS2 Classics (PS3-Pro/PSN-Content database, 298 titles): the official `.pkg` + RAP key downloads from the PlayStation CDN and the console service decrypts the disc image out of it (`.iso` for DVD titles, raw-CD `.bin` for CD titles); the package is deleted afterwards. These join the matching vimm title as an extra "PSN" version (63 titles exist only as PSN Classics)
- Download destination picker: press X to choose the PS5 internal drive (`/data/PCSX2/games`), external storage mounted at `/mnt/ext0` (`/mnt/ext0/PCSX2/games`), external storage mounted at `/mnt/ext1` (`/mnt/ext1/PCSX2/games`), plus a custom folder
- Download queue with pause / resume
- In PS5SX2 tab in the top bar where games can be removed from the emulator's games folder with Square
- Parallel downloads: disc mirrors, direct sources and PSN Classics use an 8-connection ranged downloader (with resume and single-stream fallback)
- Built-in self-update from GitHub releases: the prompt downloads + stages the release, the updater swaps the package and shows a PS5 notification; open the app again to run the new version
- Automatic diagnostic reports from every console (app + service + updater logs)

## Install

Grab the latest release from [Releases](https://github.com/DoctorXGR/ps2-store/releases)
and follow the INSTALL.txt inside. The app registers on the console as PPSA99421.

`ps2d.elf` is a background service, not an app — launching it by hand from an ELF
loader or file manager does nothing visible. Open the ActionSTORE PS2 tile instead; it
starts the service itself. Keep `catalog.jsonl` next to `eboot.bin` in the package folder.

No HEN is needed, and every firmware up to 14.42 is covered. The service payload
(`ps2d.elf`, `updater.elf`) and the bundled loader are built with the current PS5
payload SDK, which knows the 14.00, 14.10, 14.20, 14.22, 14.23, 14.40 and 14.42
kernel offsets.

- **Firmware 13.60 and below:** run kstuff + ShadowMountPlus + the bundled loader
  (`extras/elfldr-ps5.elf`, [ps5-payload-dev/elfldr](https://github.com/ps5-payload-dev/elfldr)
  v0.28, GPL-3.0, rebuilt for 14.00–14.42) at boot; add it to the same autoload list
  as the other two, once.
- **Firmware 14.00–14.42 (ElNino):** the jailbreak already starts its own ELF loader
  on port 9021 when the chain finishes — don't add the bundled elfldr on top of it.
  Re-run the chain, then open the tile.

## Catalogue

Built by `catalog/scrape_ps2.mjs` + `catalog/build_catalog.mjs` (metadata cached by
`catalog/fetch_meta.mjs`) from the same sources the PS3 store uses, PS2 only:

- **vimm.net PS2 Vault** — the complete Redump PS2 disc set, per release (title, region,
  serial, version, size, media id). Download resolves per job to `dl2.vimm.net`.
- **romspedia.com** — PS2 listing with direct zip links (titles not already in the Vault)
- **PS3-Pro/PSN-Content** — PlayStation Store PS2 Classics (`resources/database/content/official/games.tsv`,
  the `(PS2 Classic)` rows): title id, region, `.pkg` link and the 16-byte RAP key. The service
  (`native/service/ps2psn.c`) reads the AES-128-CTR package, takes `USRDIR/ISO.BIN.ENC` out of it,
  derives the content key from the RAP and decrypts the image (AES-128-CBC segments), strips the
  LIMG trailer and writes `.iso` (2048-byte DVD image) or `.bin` (raw 2352-byte CD image).
  Two rows have no usable key (`MISSING` / empty RAP) and are skipped
- **dlpsgame.com** — PS2 posts kept only as a gap report (`data/candidates/dlpsgame-gaps.json`)
- **ps3-roms.com** — PS2 console has no entries today

Metadata for cards, genres, release dates and cover art comes from
[fkweb.com.br PS2](https://fkweb.com.br/site/ps2/),
[Tom-Bruise/PS2-OPL-CFG-Database](https://github.com/Tom-Bruise/PS2-OPL-CFG-Database) (ScreenScraper genres),
[codermert/playnite-ps2-store](https://github.com/codermert/playnite-ps2-store) (Wikidata),
PS3-Pro/PSN-Content `launchbox/ps2.json` and
[xlenore/ps2-covers](https://github.com/xlenore/ps2-covers) (box art by serial).

## Credits

- [Swordpdf/PS5SX2](https://github.com/Swordpdf/PS5SX2) — the PS2 emulator this feeds
- [ps5-payload-dev/elfldr](https://github.com/ps5-payload-dev/elfldr) — the bundled ELF loader (GPL-3.0)
- vimm.net — the PS2 Vault
