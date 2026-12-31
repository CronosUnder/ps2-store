# ActionSTORE PS2 v0.2.0

**The PlayStation Store PS2 Classics are now a source: 298 PS2 Classics from the
PS3-Pro/PSN-Content database (`official/games.tsv`) are in the catalogue and the
console service downloads the official `.pkg` and decrypts the disc image out
of it.**

## Added: PS2 Classics (PSN-Content) source

- `catalog/scrape_ps2.mjs` gained a `psn` source: every `(PS2 Classic)` row of
  the PSN-Content database with a usable RAP key (298 of 300; two rows carry
  `MISSING` / no RAP and are skipped).
- `catalog/build_catalog.mjs` merges them: 296 PSN variants on 271 cards (233 join
  the matching vimm title as an extra `EU PSN` / `US PSN` / `JP PSN` / `ASIA PSN`
  version; 63 titles exist only as PS2 Classics - e.g. Donald Duck: Goin'
  Quackers, Garou: Mark of the Wolves, Midnight Club 3: Dub Remix).
  Catalogue: **6,493 titles / 10,161 variants** (was 6,430 / 9,865).
- New `native/service/ps2psn.c`: converts a PS2 Classic package to a disc image,
  all on the console:
  1. the PS3 `.pkg` payload is AES-128-CTR (fixed PS3 package key, RIV from the
     header); the item table names `USRDIR/ISO.BIN.ENC`,
  2. the 16-byte RAP key from the catalogue is turned into the klicensee and
     the ISO.BIN.ENC data key is derived from it; its 0x4000-byte segments are
     AES-128-CBC (IV 0) decrypted in a streaming pass (no 4 GB temp copy),
  3. the trailing 0x4000 `LIMG` block is stripped and the extension is picked
     from the data: DVD titles (2048-byte sectors) land as `.iso`, CD titles
     (raw 2352-byte sectors) as `.bin` in the PS5SX2 games folder.
  The `.pkg` is deleted afterwards. `rx "psn"` variants carry the key in `kl`.
- Verified on host: a CD title (Chess Challenger, 31,298,064 bytes `.bin`) and a
  DVD title (Donald Duck Goin' Quackers, 884,834,304 bytes `.iso`) decrypt
  byte-identically to the reference implementation, with the PVD + PLAYSTATION
  signatures at the right offsets; the end-to-end `host-psn-test.sh` job
  (HTTP -> download -> decrypt -> games folder) passes, as do the existing
  service and disc tests against the new catalogue.

- Version 0.2.0 (`contentVersion` `00.002.000`).
