Bundled ELF loader
==================

elfldr-ps5.elf is ps5-payload-dev/elfldr v0.28 (GPL-3.0, see LICENSE-elfldr.txt),
rebuilt from source with the current ps5-payload SDK so its runtime knows the
kernel offsets for 14.00, 14.10, 14.20, 14.22, 14.23, 14.40 and 14.42 (the
upstream v0.28 release binary stops at 14.22):
https://github.com/ps5-payload-dev/elfldr/releases/tag/v0.28

It listens on port 9021 and is what ActionSTORE PS3 uses to start ps3d.elf and
updater.elf. No HEN is needed - kstuff + ShadowMountPlus + elfldr is enough.

Firmware 13.60 and below - load it at boot next to kstuff and ShadowMountPlus
(add once to your autoloader):

    kstuff.elf
    shadowmountplus.elf
    !3000
    elfldr-ps5.elf

Firmware 14.00-14.42 (ElNino) - do NOT add this file. ElNino's chain already
starts its own ELF loader on port 9021 when it finishes; that loader is the one
for 14.xx and the store uses it directly. Just re-run the chain, then open the
tile.

On the console the file sits at:
    /data/homebrew/PPSA99424/extras/elfldr-ps5.elf

On 13.60 and below keep elfldr last in the list: starting it replaces the
loader that is already running (e.g. Payload Manager's built-in one), so a
short delay before it helps.
