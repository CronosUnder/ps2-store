# ActionSTORE PS2 v0.2.1

**Downloads work again: every PS2 game that has a working mirror is fetched from it
first (vimm's own PS2 file host, dl2.vimm.net, answers HTTP 500 to everything).**

## Fixed: "Downloading archive..." stuck at 0% for vimm games

- Root cause (from the service log): vimm's download host for PS2/Wii titles,
  `dl2.vimm.net`, returns **HTTP 500** with an empty body for every request -
  token or not, from the console and from a browser alike. `dl3.vimm.net` (PS1,
  SNES,...) still works; dl2 does not. Nothing the console sends changes that.
- So the catalogue now carries a **download mirror** for every vimm variant:
  - `rs` - **romsfun.com** Redump archive (5,461 PS2 games, zip per Redump
    name). The signed link is minted per job: `admin-ajax.php` ticket ->
    ~7 s wait -> signed `sto.romsfast.com` URL (24 h). New in ps2d:
    `romsfun_resolve()` (form POST helper `http_post_mem`).
  - `mu`/`mn` - a direct file URL: **CHD Station** lossless `.chd` (by serial,
    ~1,050 variants) and **romspedia** zips for the few titles neither covers.
  - a `.chd` / `.iso` mirror is moved straight into the games folder (no
    unpacking); zips/7z go through the usual safe extractor.
- ps2d tries the mirror first, then the catalogue's own source (vimm vault page
  -> dl2) as a fallback, and fails fast instead of retrying a dead host for a
  minute (`download_single_stream` takes a max-attempts argument, 404/403/410
  stop at once, the job error names both the mirror and vimm's answer).
- New scrapers: `catalog/scrape_romsfun.mjs` (WordPress REST `rom` type,
  console=8, one download-page request per game; paced + resumable),
  `catalog/scrape_chdstation.mjs` (sitemap + per-game page + /download).
  `catalog/build_catalog.mjs` attaches the mirrors (CHD by serial -> romsfun by
  Redump name -> romspedia by title/region) and reports the counts.
- Catalogue still 6,493 titles / 10,161 variants; the vimm source itself stays
  as the fallback and comes back automatically when vimm fixes dl2.

## Added: music mute button (top right)

- A pill at the far right of the top bar: speaker glyph + `MUSIC ON` /
  `MUSIC OFF`. **R3** (keyboard `R`) toggles it; it flashes green/amber when it
  changes and the state is saved in `/data/ps2store.conf` (`music=off`) so it
  survives restarts. The hint bar on the Store, Detail and Downloads screens
  shows `R3 Music`.
- `audio.h`: `audio_muted()`, `audio_set_muted()`, `audio_toggle()`; the audio
  callback outputs silence while muted.

- Version 0.2.1 (`contentVersion` `00.002.001`).
