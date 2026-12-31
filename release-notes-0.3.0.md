# ActionSTORE PS2 v0.3.0

**Big update: much faster downloads (all sources now use parallel range
workers), a denser 24-games-per-screen store grid with a cached background
and parallel cover loading, clean non-muffled music with no constant static,
and a proper update prompt after installing.**

## Added: R3 Music hint on the Store grid

- The bottom hint bar of the Store screen now shows `R3 · Music` on the
  populated poster grid as well as the empty state, Detail and Downloads
  screens. R3 (keyboard `R`) toggles the soundtrack and the top-right
  `MUSIC ON / MUSIC OFF` pill flashes green / amber when it changes.

## Fixed: music sounded muffled and had constant static

- Removed the vinyl hiss / crackle generator that read as constant static on
  the console speakers (the noise generator is now only used for the snare
  brush and hats while they actually play).
- Opened the master low-pass from 9 kHz to 16.5 kHz and added a little upper
  harmonic content to the Rhodes chords and bell melody, so the soundtrack is
  no longer muffled.

## Added: faster downloads for every source

- The disc / archive mirrors (CHD Station `.chd`, romsfun zips, romspedia),
  the direct sources and the PlayStation Store PS2 Classics `.pkg` packages
  now go through the **parallel range downloader**: a 1-byte range probe
  finds the file size, then **8 connections** fetch segments of the file at
  once (resumable via a `.segs` state file). The old single-stream path is
  still the automatic fallback when a host ignores `Range`.
- PSN Classic packages were previously downloaded single-stream even though
  Sony's CDN throttles one connection to a few MB/s - this is the biggest
  speed-up.
- Larger libcurl transfer buffers (512 KB) and raw (non-gzip) transfer
  encoding on downloads for fewer syscalls and no transfer-length surprises.
- Smaller files (> 8 MB) now qualify for parallel download, segment state is
  persisted for pause/resume, and the romsfun ticket wait no longer adds an
  extra second.

## Changed: denser Store grid and a faster UI

- Poster wall is now **8 x 3 = 24 games per screen** (was 6 x 2 = 12), with
  smaller cards and a full page of 72 loaded per catalogue request.
- The background (gradients, orbs, ambient cover + veil) is composed **once
  into a cached texture** per selection instead of being alpha-blended from
  scratch every frame on the software renderer.
- Text textures use a direct-mapped hash cache and text widths are cached, so
  clipped titles and hint bars no longer re-measure with TrueType dozens of
  times per frame.
- Covers are fetched by **4 parallel workers** (was 1 at a time) and are
  cached together with a small thumbnail for the ambient backdrop.

## Changed: self-update prompts you to reopen the app

- The updater (`updater.elf`) no longer tries to relaunch the title itself
  (the relaunch often raced the console's content scan). It stops the
  service, closes the app, swaps the package in place and shows a **PS5
  notification**: "ActionSTORE PS2 updated to vX — open ActionSTORE PS2
  again to start the new version".
- The in-app update flow texts now say the app will close and that you open
  it again yourself when the notification appears.

- Version 0.3.0 (`contentVersion` `00.003.000`).

Also includes everything from the unpublished 0.2.1 notes: vimm's dead
`dl2.vimm.net` host is bypassed with per-title mirrors (romsfun / CHD
Station / romspedia) and the `MUSIC ON/OFF` pill.
