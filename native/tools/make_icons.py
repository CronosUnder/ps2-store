#!/usr/bin/env python3
"""Build the ActionSTORE PS2 app icon + top-bar brand mark from the store art.

Source: assets/ActionSTORE-PS2.png (the store artwork, 1024x1024).

Outputs:
  src/brand_ps2.h               embedded 96x96 PNG (top bar mark, drawn by main.c)
  sce_sys/icon0.png             512x512 PS5 title icon
  package/PPSA99421/sce_sys/icon0.png  copy of the icon
Run from native/: python tools/make_icons.py
"""
from __future__ import annotations

import io
import os
import sys
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "assets", "ActionSTORE-PS2.png")
BRAND_H = os.path.join(ROOT, "src", "brand_ps2.h")
ICON = os.path.join(ROOT, "sce_sys", "icon0.png")
PKG_ICON = os.path.join(ROOT, "package", "PPSA99421", "sce_sys", "icon0.png")


def load_art() -> Image.Image:
    if not os.path.isfile(SRC):
        raise SystemExit(f"missing source artwork: {SRC}")
    img = Image.open(SRC).convert("RGB")
    w, h = img.size
    side = min(w, h)
    if w != h:
        left = (w - side) // 2
        top = (h - side) // 2
        img = img.crop((left, top, left + side, top + side))
    return img


def embed_png(path: str, png_bytes: bytes) -> None:
    name = "brand_ps2_png"
    out = ["// ActionSTORE PS2 brand mark (embedded 96x96 PNG from assets/ActionSTORE-PS2.png).",
           "// Drawn in the native app top bar; loaded once with ui_img_load().",
           "#pragma once",
           f"static const unsigned char {name}[] = {{"]
    step = 24
    for i in range(0, len(png_bytes), step):
        out.append(",".join(f"0x{b:02x}" for b in png_bytes[i:i + step]) + ",")
    out.append("};")
    out.append(f"static const unsigned int {name}_len = {len(png_bytes)}u;")
    with open(path, "w", newline="\n") as fh:
        fh.write("\n".join(out) + "\n")


def main() -> int:
    art = load_art()

    icon = art.resize((512, 512), Image.LANCZOS)
    os.makedirs(os.path.dirname(ICON), exist_ok=True)
    icon.save(ICON, "PNG", optimize=True)
    os.makedirs(os.path.dirname(PKG_ICON), exist_ok=True)
    icon.save(PKG_ICON, "PNG", optimize=True)

    brand = art.resize((96, 96), Image.LANCZOS)
    buf = io.BytesIO()
    brand.save(buf, "PNG", optimize=True)
    embed_png(BRAND_H, buf.getvalue())
    print(f"icon0.png {icon.size} -> {ICON}")
    print(f"brand_ps2.h {len(buf.getvalue())} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
