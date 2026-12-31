#pragma once
#include <stddef.h>

/* Convert a PlayStation Store "PS2 Classic" package (the .pkg files the
   PS3-Pro/PSN-Content database links to) into a PS2 disc image the PS5SX2
   emulator reads.

   Steps, all local:
     1. the .pkg payload is AES-128-CTR (fixed PS3 package key, RIV from the
        header); the item table names USRDIR/ISO.BIN.ENC,
     2. ISO.BIN.ENC is a container (0x4000 header + [meta, data] groups) whose
        0x4000 data segments are AES-128-CBC(IV 0) under a key derived from the
        title's klicensee (the 16-byte RAP column of the database),
     3. the decrypted stream is the disc image followed by a 0x4000 "LIMG"
        trailer, which is stripped.
   CD titles decrypt to a raw 2352-byte/sector image (.bin), DVD titles to a
   2048-byte/sector ISO (.iso) - the extension is picked from the data.

   klic_hex is the 16-byte klicensee in hex (the catalogue variant's "kl").
   Output goes to <out_stem>.iso or <out_stem>.bin (written through a .part
   file and renamed) and its path is returned in out_path.
   Returns 0 on success; -1 with a message in err otherwise. */
int psn_classic_convert(const char* pkg_path, const char* klic_hex, const char* out_stem, char* out_path, size_t outcap,
                        char* err, size_t errcap);
