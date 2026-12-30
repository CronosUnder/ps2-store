# ActionSTORE PS2 v0.1.0

First release of ActionSTORE PS2 (PPSA99421) — the PS2 game store for PS5SX2.

- PS2 catalogue built from the same sites the PS3 store uses, PS2 only:
  - vimm.net PS2 Vault — full Redump PS2 set (all regions, multi-disc, revisions), downloads via dl2.vimm.net with token refresh + rate-limit retry
  - romspedia.com — PS2 direct zip links for titles not in the Vault
  - dlpsgame.com / ps3-roms.com — scraped for the gap report only
- 6,430 titles / 9,865 regional + disc versions (US, EU, JP, Asia, Korea, Australia, ...), one card per game
- Cover art by serial (xlenore/ps2-covers), genre categories (ScreenScraper via PS2-OPL-CFG-Database + fkweb + Wikidata/Playnite fallback), release dates (LaunchBox/OPL/fkweb), search
- Downloads extract the archive safely (zip / 7z / rar; unsafe paths refused) and put the disc image straight into the PS5SX2 games folder:
  - internal: /data/PCSX2/games
  - external: /mnt/ext1/PCSX2/games
  - custom folder (Square in the destination picker)
  - ISO, BIN (raw CD dump), IMG, CHD, CSO, ZSO are all placed with their own extension — PS5SX2 lists them all
- In PS5SX2 tab: library view with removal (Square) of a game's disc image(s)
- Download queue with pause / resume, retry on HTTP 429, resume via Range requests
- Self-update from GitHub releases, diagnostic reports, original soundtrack
- Service (ps2d.elf) on loopback :34283, app PPSA99421, bundled ELF loader unchanged
